/* Lumix DC-S5 (MC801 V2.9) General-Purpose Cross-CPU Network Layer (RTOS Core)
 *
 * Ultra-lean (~2.5 KB .text, ~400 B .bss) transport over:
 *   - Control doorbell : Panasonic ICC Ch3 (0xC003 -> CPU3 /dev/icc3 via SGI14;
 *                        ICC Ch2 0xC002 is reserved for CPU3 Stage-1 s5ldr)
 *   - Data plane       : 384 KiB shared-memory dual ring + ZC pools @ 0x87A00000
 *
 * Strict Zero-Overhead Guarantee when disabled:
 *   - s5_net_poll() returns on its first branch (if (!s_net.enabled) return 0;)
 *   - Zero ICC writes, zero SHM touches, zero sockets while disabled.
 */
#include "s5_net_abi.h"
#include "s5_auth.h"
#include "s5_bt_abi.h"
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"
#include "s5_heap_abi.h"
#include "s5_cpu3.h"
#include "s5_memmap.h"
#include "generated/s5_redlines.h"
#include "s5_sdk.h"

typedef struct {
    uint8_t          used;
    uint8_t          auth_req;
    uint16_t         port;
    s5_net_accept_cb on_accept;
    s5_net_event_cb  on_event;
    void            *ctx;
} S5NetListener;

typedef struct {
    uint8_t         used;
    uint8_t         rx_phys_active;
    uint8_t         phys_tx_inflight;
    uint8_t         auth_state; /* 0 = bypass/normal, 1 = awaiting LATH proof, 2 = authed */
    s5_net_event_cb on_event;
    void           *ctx;
    uint32_t        rx_phys_va;
    uint32_t        rx_phys_len;
    uint32_t        rx_phys_token;
} S5NetConn;

#define S5_NET_LATH_CHAL_LEN    24u
#define S5_NET_LATH_PROOF_LEN   56u
#define S5_NET_LATH_ACK_LEN     8u
#define S5_NET_LATH_TIMEOUT_MS  5000u

typedef struct {
    uint32_t peer_ip;
    uint16_t peer_port;
    int8_t   lid;
    uint8_t  rx_len;
    uint32_t start_ms;
    uint32_t auth_epoch;
    uint8_t  nonce[S5_AUTH_NONCE_LEN];
    uint8_t  rx[S5_NET_LATH_PROOF_LEN];
} S5NetAuthSlot;

typedef struct {
    uint8_t       used;
    uint8_t       phys_tx_inflight; /* Pending UDP SEND_PHYS DMA transfers */
    uint16_t      bound_port;
    s5_net_udp_cb on_event;
    void         *ctx;
} S5NetUdp;

typedef struct {
    uint8_t        used;
    uint8_t        xfer_mode;    /* 0 = idle, 1 = TX active, 2 = RX active */
    uint16_t       bound_port;
    int8_t         owner_slot;
    uint8_t        open_pending; /* 1 while BUDP_OPEN_ACK is still in-flight from CPU3 */
    uint8_t        pad[2];
    uint32_t       xfer_va;
    uint32_t       xfer_len;
    uint32_t       xfer_token;
    s5_net_budp_cb on_event;
    void          *ctx;
} S5NetBudp;

typedef struct {
    uint8_t        used;
    int8_t         owner_slot;
    uint8_t        pad[2];
    s5_bt_event_cb on_event;
    void          *ctx;
} S5BtListener;

typedef struct {
    uint8_t       enabled;
    uint8_t       enable_refcnt;
    uint8_t       zc_tx_cursor;
    uint8_t       mt6630_hw_on;
    uint16_t      enable_retry_ticks;
    uint8_t       enable_retry_count;
    uint8_t       last_linux_ready;
    uint8_t       fast_shutdown;
    uint8_t       bt_refcnt;
    uint8_t       bt_owner_refs[S5_PLUGIN_MAX_COUNT + 2u];
    uint8_t       bt_lease_active;
    int8_t        bt_lease_owner;
    char          bt_lease_tag[S5_BT_LEASE_TAG_MAX];
    uint8_t       no_daemon;
    uint8_t       cpu3_launched;
    uint8_t       cpu3_seen_running;
    uint8_t       pure_shm_compat;
    uint32_t      launch_tick_ms;
    void         *sae_stage_buf;
    volatile uint32_t poll_busy;
    volatile uintptr_t active_cb_pc;
    volatile uint8_t  detached_firing;
    uint8_t           detached_pad[3];
    S5TaskMutex       tx_lock;
    S5TaskMutex       ctrl_lock;
    volatile uint32_t zc_rx_retained_mask[2];
    int32_t           zc_rx_cur_slot;
    uint8_t           zc_rx_cur_retained;
    uint8_t           zc_rx_pad[3];
    S5NetListener  listeners[S5_NET_MAX_LISTENERS];
    S5NetConn      conns[S5_NET_MAX_CONNS];
    S5NetAuthSlot *auth_slots; /* Lazily allocated only when an auth_req listener is created */
    S5NetUdp      udps[S5_NET_MAX_UDP];
    S5NetBudp     budps[S5_NET_MAX_BUDP];
    S5BtListener  bt_listeners[S5_BT_MAX_LISTENERS];
    S5BtStatus    bt_status;
    s5_net_wifi_scan_cb wifi_scan_cb;
    void               *wifi_scan_ctx;
    s5_net_c3_exec_cb   c3_exec_cb;
    void               *c3_exec_ctx;
    uint32_t            c3_exec_seq;
} S5NetCoreState;

#define S5_NET_ENABLE_RETRY_TICKS 100u /* ~1.0s between cold-boot ICC_ENABLE retries */
#define S5_NET_ENABLE_RETRY_MAX     2u /* initial + 2 retries = 3 slots << 8-slot global icc_localbuf */
#define S5_BT_OWNER_NONE          (-2)

static S5NetCoreState s_net;

#ifdef S5_HOST_TEST
static int32_t s_bt_test_caller_owner = -1;
void s5_bt_test_set_caller_owner(int32_t owner) {
    s_bt_test_caller_owner = owner;
}
#endif

static int32_t bt_resolve_caller_owner(uintptr_t ret_pc) {
#ifdef S5_HOST_TEST
    (void)ret_pc;
    return s_bt_test_caller_owner;
#else
    return s5_plugin_find_owner_by_pc(ret_pc & ~(uintptr_t)1u);
#endif
}

static uint32_t bt_owner_idx(int32_t owner) {
    if (owner == -1) return 0u;
    if (owner >= 0 && (uint32_t)owner < S5_PLUGIN_MAX_COUNT) return (uint32_t)owner + 1u;
    return (uint32_t)S5_PLUGIN_MAX_COUNT + 1u;
}

static void bt_reset_owner_refs(void) {
    s_net.bt_refcnt = 0u;
    for (uint32_t i = 0u; i < (uint32_t)(S5_PLUGIN_MAX_COUNT + 2u); ++i)
        s_net.bt_owner_refs[i] = 0u;
}

static void bt_reset_lease_and_refs(void) {
    bt_reset_owner_refs();
    s_net.bt_lease_active = 0u;
    s_net.bt_lease_owner  = S5_BT_OWNER_NONE;
    for (uint32_t i = 0u; i < S5_BT_LEASE_TAG_MAX; ++i) s_net.bt_lease_tag[i] = '\0';
}

static int bt_lease_allows_owner_locked(int32_t owner) {
    if (!s_net.bt_lease_active) return 1;
    return ((int32_t)s_net.bt_lease_owner == owner) ? 1 : 0;
}

static inline void net_zc_rx_mask_clear_all(void) {
    __atomic_store_n(&s_net.zc_rx_retained_mask[0], 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_net.zc_rx_retained_mask[1], 0u, __ATOMIC_RELEASE);
}

static inline void net_zc_rx_mask_set(uint32_t sid) {
    (void)__sync_fetch_and_or(&s_net.zc_rx_retained_mask[sid >> 5], 1u << (sid & 31u));
}

static inline __attribute__((unused)) void net_zc_rx_mask_clear(uint32_t sid) {
    (void)__sync_fetch_and_and(&s_net.zc_rx_retained_mask[sid >> 5], ~(1u << (sid & 31u)));
}

static inline int net_zc_rx_mask_test_and_clear(uint32_t sid) {
    uint32_t bit = 1u << (sid & 31u);
    uint32_t prev = __sync_fetch_and_and(&s_net.zc_rx_retained_mask[sid >> 5], ~bit);
    return ((prev & bit) != 0u) ? 1 : 0;
}

static inline void net_conn_reset_dma_fields(S5NetConn *c) {
    c->rx_phys_active   = 0u;
    c->rx_phys_va       = 0u;
    c->rx_phys_len      = 0u;
    c->rx_phys_token    = 0u;
    c->phys_tx_inflight = 0u;
}

#ifdef S5_HOST_TEST
static uint8_t *s_host_shm = 0;
void s5_net_host_set_shm(void *shm_base) {
    s_host_shm = (uint8_t *)shm_base;
}
static inline volatile uint8_t *net_shm_base(void) {
    return (volatile uint8_t *)s_host_shm;
}
static inline void net_dmb(void) {}
#else
static inline volatile uint8_t *net_shm_base(void) {
    return (volatile uint8_t *)(uintptr_t)S5_NET_SHM_PHYS_ADDR;
}
static inline void net_dmb(void) {
    __asm__ volatile("dmb sy" ::: "memory");
}
#endif

static uint32_t net_ring_used(uint32_t head, uint32_t tail, uint32_t cap) {
    if (head >= cap || tail >= cap) return 0u;
    return (head >= tail) ? (head - tail) : (cap - tail + head);
}

static uint32_t net_ring_free(uint32_t head, uint32_t tail, uint32_t cap) {
    if (cap == 0u || head >= cap || tail >= cap) return 0u;
    return (cap - 1u) - net_ring_used(head, tail, cap);
}

static void net_copy_to_uncached(volatile uint8_t *dst, const uint8_t *src, uint32_t len) {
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

static void net_copy_from_uncached(uint8_t *dst, const volatile uint8_t *src, uint32_t len) {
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

static void net_ring_write(volatile uint8_t *buf, uint32_t cap, uint32_t pos,
                           const uint8_t *src, uint32_t len) {
    if (len == 0u) return;
    uint32_t first = cap - pos;
    if (first > len) first = len;
    net_copy_to_uncached(buf + pos, src, first);
    if (len > first)
        net_copy_to_uncached(buf, src + first, len - first);
}

static void net_ring_read(const volatile uint8_t *buf, uint32_t cap, uint32_t pos,
                          uint8_t *dst, uint32_t len) {
    if (len == 0u) return;
    uint32_t first = cap - pos;
    if (first > len) first = len;
    net_copy_from_uncached(dst, buf + pos, first);
    if (len > first)
        net_copy_from_uncached(dst + first, buf, len - first);
}

static void net_icc_kick(uint32_t op) {
    S5NetIccDoorbell db;
    db.magic    = S5_NET_SHM_MAGIC;
    db.op       = op;
    db.shm_phys = S5_NET_SHM_PHYS_ADDR;
    db.shm_size = S5_NET_SHM_SIZE;
    (void)s5_fw_icc_write(S5_NET_ICC_CH_LINUX, &db, (uint32_t)sizeof(db), 50);
}

/* Standalone RTOS MT6630 Hardware Power Rail & SDIO0 Pinmux Control.
 * Exact 1:1 replica of verified MC801 V2.90 09_postboot5 vWlanModuleInit @ 0x07F57520
 * (using permanent 03_program.bin SSOT symbols + SDIO0 0x7C30xxxx pad registers):
 *   1. s5_fw_pmic_gpio_set(0x00010000, 1) — SPI reg 0x44C bit0 (assert MT6630 reset)
 *   2. s5_fw_wlan_pwr_rail(1)             — SPI reg 0x488 bit2 (MT6630 main power rail ON)
 *   3. s5_fw_rtos_dly_tsk(50)             — 50 ms power rail ramp delay
 *   4. s5_fw_pmic_gpio_set(0x00010000, 0) — SPI reg 0x44C bit0 (release MT6630 reset)
 *   5. s5_fw_rtos_dly_tsk(155)            — 155 ms MT6630 PMU / 26 MHz XO startup delay
 *   6. *(0x7C30A610) &= ~0x7F; *(0x7C30AB48) = *(0x7C30AB44) = 0x00130700 (SDIO0 pads)
 * Coexistence: checks stock netmw_init_net_module refcount bitmask @ 0x0C11BC5C before
 * powering on or cutting power so stock Wi-Fi/BT is never disturbed. */
#define S5_VA_NETMW_PWR_REFMASK  0x0C11BC5Cu
#define S5_MMIO_SDIO_PAD_CTRL    0x7C30A610u
#define S5_MMIO_SDIO_DRV_B44     0x7C30AB44u
#define S5_MMIO_SDIO_DRV_B48     0x7C30AB48u

static void net_mt6630_hw_power_on(void) {
    if (s_net.mt6630_hw_on) return;
#ifdef S5_HOST_TEST
    s_net.mt6630_hw_on = 1u;
#else
    if (*(volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK != 0u) return;
    (void)s5_fw_pmic_gpio_set(0x00010000u, 1u);
    (void)s5_fw_wlan_pwr_rail(1u);
    (void)s5_fw_rtos_dly_tsk(50u);
    (void)s5_fw_pmic_gpio_set(0x00010000u, 0u);
    (void)s5_fw_rtos_dly_tsk(155u);
    *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_PAD_CTRL &= ~0x7Fu;
    *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_DRV_B48   = 0x00130700u;
    *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_DRV_B44   = 0x00130700u;
    s_net.mt6630_hw_on = 1u;
    S5_LOG("[net] MT6630 HW power ON\n");
#endif
}

static void net_mt6630_hw_power_off(void) {
    if (!s_net.mt6630_hw_on) return;
    s_net.mt6630_hw_on = 0u;
#ifndef S5_HOST_TEST
    if (*(volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK == 0u) {
        (void)s5_fw_wlan_pwr_rail(0u);
        S5_LOG("[net] MT6630 HW power OFF\n");
    }
#endif
}

static int net_tx_push2_locked(volatile uint8_t *shm, uint16_t type, int32_t handle,
                               const void *p1, uint16_t l1, const void *p2, uint16_t l2,
                               int *out_need_kick) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    volatile uint8_t *tx_buf = shm + S5_NET_TX_RING_OFF;
    uint32_t cap = hdr->tx_cap;
    uint32_t len = (uint32_t)l1 + (uint32_t)l2;
    if (cap == 0u || cap > S5_NET_TX_RING_CAP || len > S5_NET_MAX_FRAME_PAYLOAD)
        return S5_NET_ERR_INVAL;

    uint32_t pad_len = (len + 3u) & ~3u;
    uint32_t total = (uint32_t)sizeof(S5NetFrameHdr) + pad_len;

    uint32_t head = hdr->tx_head;
    uint32_t tail = hdr->tx_tail;
    net_dmb();
    if (head >= cap || tail >= cap || net_ring_free(head, tail, cap) < total) {
        hdr->rtos_drops++;
        return S5_NET_ERR_FULL;
    }
    if ((l1 > 0u && !p1) || (l2 > 0u && !p2))
        return S5_NET_ERR_INVAL;
    int was_empty = (head == tail);

    S5NetFrameHdr fh;
    fh.type = type;
    fh.len = (uint16_t)len;
    fh.handle = handle;

    uint32_t pos = head;
    net_ring_write(tx_buf, cap, pos, (const uint8_t *)&fh, (uint32_t)sizeof(fh));
    pos = (pos + (uint32_t)sizeof(fh)) % cap;
    if (l1 > 0u && p1) {
        net_ring_write(tx_buf, cap, pos, (const uint8_t *)p1, l1);
        pos = (pos + l1) % cap;
    }
    if (l2 > 0u && p2) {
        net_ring_write(tx_buf, cap, pos, (const uint8_t *)p2, l2);
        pos = (pos + l2) % cap;
    }
    if (pad_len > len) {
        uint8_t zeros[4] = { 0u, 0u, 0u, 0u };
        net_ring_write(tx_buf, cap, pos, zeros, pad_len - len);
        pos = (pos + (pad_len - len)) % cap;
    }
    net_dmb();
    hdr->tx_head = pos;
    hdr->tx_frames++;
    hdr->tx_bytes += len;
    net_dmb();
    uint32_t tail_after = hdr->tx_tail;
    uint32_t lready     = hdr->linux_ready;
    if (out_need_kick && lready != 0u && (was_empty || tail_after == head))
        *out_need_kick = 1;
    return S5_NET_OK;
}

static int net_tx_push2(uint16_t type, int32_t handle, const void *p1, uint16_t l1,
                        const void *p2, uint16_t l2) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    int need_kick = 0;
    s5_mutex_lock(&s_net.tx_lock);
    int rc = s_net.enabled
             ? net_tx_push2_locked(shm, type, handle, p1, l1, p2, l2, &need_kick)
             : S5_NET_ERR_DISABLED;
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return rc;
}

static int net_tx_push(uint16_t type, int32_t handle, const void *payload, uint16_t len) {
    return net_tx_push2(type, handle, payload, len, 0, 0u);
}

static int net_rx_pop(S5NetFrameHdr *out_hdr, uint8_t *out_payload) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return 0;

    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    volatile uint8_t *rx_buf = shm + S5_NET_RX_RING_OFF;
    uint32_t cap = hdr->rx_cap;
    if (cap == 0u || cap > S5_NET_RX_RING_CAP) return 0;

    uint32_t head = hdr->rx_head;
    uint32_t tail = hdr->rx_tail;
    net_dmb();
    if (head >= cap || tail >= cap) {
        hdr->rx_tail = 0u;
        hdr->rtos_drops++;
        net_dmb();
        return 0;
    }
    uint32_t avail = net_ring_used(head, tail, cap);
    if (avail < (uint32_t)sizeof(S5NetFrameHdr)) return 0;

    S5NetFrameHdr fh;
    net_ring_read(rx_buf, cap, tail, (uint8_t *)&fh, (uint32_t)sizeof(fh));
    if (fh.len > S5_NET_MAX_FRAME_PAYLOAD) {
        hdr->rx_tail = head;
        hdr->rtos_drops++;
        net_dmb();
        return 0;
    }
    uint32_t pad_len = (fh.len + 3u) & ~3u;
    uint32_t total = (uint32_t)sizeof(fh) + pad_len;
    if (avail < total) return 0;

    uint32_t pos = (tail + (uint32_t)sizeof(fh)) % cap;
    if (fh.len > 0u)
        net_ring_read(rx_buf, cap, pos, out_payload, fh.len);
    pos = (tail + total) % cap;
    net_dmb();
    hdr->rx_tail = pos;
    net_dmb();
    *out_hdr = fh;
    return 1;
}

static inline void net_budp_reset_slot(S5NetBudp *b) {
    b->used         = 0u;
    b->xfer_mode    = 0u;
    b->open_pending = 0u;
    b->bound_port   = 0u;
    b->owner_slot   = -1;
    b->xfer_va      = 0u;
    b->xfer_len     = 0u;
    b->xfer_token   = 0u;
    b->on_event     = 0;
    b->ctx          = 0;
}

static inline uint32_t net_bus_pa_to_cache_va(uint32_t bus_pa) {
    /* Bank-0 DRAM (bus PA 0x80000000..0xBFFFFFFF) maps to cached Low-VA 0x00000000..0x3FFFFFFF.
     * Bank-1 DRAM (bus PA 0xC0000000..0xFFFE0000) is Normal Non-Cacheable (returns 0 -> no flush). */
    return (bus_pa >= 0x80000000u && bus_pa < 0xC0000000u) ? (bus_pa - 0x80000000u) : 0u;
}

void s5_net_init(void) {
    /* Starts strictly DISABLED (0 overhead until explicitly enabled) */
    uint8_t *p = (uint8_t *)&s_net;
    for (uint32_t i = 0u; i < sizeof(s_net); ++i) p[i] = 0u;
    s5_mutex_init(&s_net.tx_lock);
    s5_mutex_init(&s_net.ctrl_lock);
    s_net.zc_rx_cur_slot     = -1;
    s_net.zc_rx_cur_retained = 0u;
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i)
        net_budp_reset_slot(&s_net.budps[i]);
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i)
        s_net.bt_listeners[i].owner_slot = -1;
    bt_reset_lease_and_refs();
}

static int net_has_boot_marker(const volatile uint8_t *shm) {
    if (!shm) return 0;
    net_dmb();
    return (*(const volatile uint32_t *)(const volatile void *)(shm + S5_NET_BOOT_MARKER_OFF) == S5_NET_BOOT_MARKER_MAGIC) ? 1 : 0;
}

static void net_clear_sae_hdr(S5NetShmHdr *hdr) {
    if (!hdr) return;
    hdr->asset_sae_phys  = 0u;
    hdr->asset_sae_size  = 0u;
    hdr->asset_sae_crc32 = 0u;
    net_dmb();
}

static void net_log_launch_err(const char *prefix, int lrc) {
    S5_LOG_BLOCK({
        char line[64];
        uint32_t p = 0u;
        s5_fmt_str(line, &p, sizeof(line), prefix);
        if (lrc < 0) {
            s5_fmt_str(line, &p, sizeof(line), "-");
            s5_fmt_u32(line, &p, sizeof(line), (uint32_t)(0 - lrc));
        } else {
            s5_fmt_u32(line, &p, sizeof(line), (uint32_t)lrc);
        }
        s5_fmt_str(line, &p, sizeof(line), "\n");
        s5_log_str(line);
    });
}

static void net_free_sae_buf(void) {
    void *buf = __sync_lock_test_and_set(&s_net.sae_stage_buf, (void *)0);
    if (buf)
        s5_heap_free(buf);
}

static void net_free_staged_assets(void) {
    net_free_sae_buf();
    /* Never free stage2_buf while CPU3 s5ldr may still be reading it via /dev/mem */
    if (!s5_cpu3_is_launch_in_flight())
        s5_cpu3_release_stage2_buf();
}

static int net_set_enabled_locked(int enable) {
    int want = enable ? 1 : 0;
    if (want) {
        if (s_net.enable_refcnt < 255u) s_net.enable_refcnt++;
        if (s_net.enabled) return S5_NET_OK;
    } else {
        if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
        if (s_net.enable_refcnt > 0u) return S5_NET_OK;
        if (!s_net.enabled) return S5_NET_OK;
    }

    volatile uint8_t *shm = net_shm_base();
    if (!shm) {
        if (want && s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
        return S5_NET_ERR_IO;
    }
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;

    if (want) {
        int has_c3ldr  = s5_cpu3_is_loader_present();
        int has_marker = net_has_boot_marker(shm);

        /* Strict v4 no-fallback guard: NEVER talk to legacy DEVKIT_NET s5netd on /dev/icc2
         * when CPU3 Stage-1 s5ldr ("C3LD" @ 0x879FFFFC) is absent! */
        if (!has_c3ldr && has_marker) {
            if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
            s_net.no_daemon = 1u;
            S5_LOG("[net] REFUSED: legacy DEVKIT_NET detected (flash s5ldr base)\n");
            return S5_NET_ERR_NO_DAEMON;
        }

        if (s_net.no_daemon) {
            /* Once confirmed absent on plain DEVKIT_BASE, fast-refuse unless s5ldr appeared */
            net_dmb();
            if (!has_c3ldr && hdr->linux_ready == 0u) {
                if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                return S5_NET_ERR_NO_DAEMON;
            }
            s_net.no_daemon = 0u;
        }

        int pure_shm_compat = 0;
#ifndef S5_HOST_TEST
        /* Sample live 1 ms clock once cleanly when s5ldr is absent:
         *   - t1 != t0 && t0 >= 8000ms -> refuse immediately (plain DEVKIT_BASE)
         *   - t1 != t0 && t0 <  8000ms -> early cold boot (let s5_net_poll() hot-load once C3LD appears)
         *   - t1 == t0                 -> frozen clock (L2 QEMU -M none pure-SHM compatibility) */
        if (!has_c3ldr) {
            uint32_t t0 = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
            (void)s5_fw_rtos_dly_tsk(20u);
            uint32_t t1 = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
            int clock_advancing = (t1 != t0) ? 1 : 0;
            has_c3ldr = s5_cpu3_is_loader_present();
            if (!has_c3ldr) {
                if (clock_advancing && t0 >= 8000u) {
                    if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                    s_net.no_daemon = 1u;
                    S5_LOG("[net] REFUSED: CPU3 s5ldr absent (flash s5ldr base)\n");
                    return S5_NET_ERR_NO_DAEMON;
                }
                if (!clock_advancing)
                    pure_shm_compat = 1;
            }
        }

        /* Never zero active SHM while CPU3 is still tearing down a previous session.
         * If s5ldr guarantees no Stage-2 process is alive (status != RUNNING), clear stale
         * linux_ready immediately instead of stalling 2s / returning BUSY. */
        net_dmb();
        if (hdr->magic == S5_NET_SHM_MAGIC && hdr->linux_ready != 0u) {
            if (has_c3ldr && s5_cpu3_get_status() != S5_C3_ST_RUNNING) {
                S5_LOG("[net] clearing stale linux_ready (s5ldr not RUNNING)\n");
                hdr->linux_ready = 0u;
                net_dmb();
            } else {
                uint32_t ticks0 = hdr->linux_ticks;
                int stale_sleep_candidate = (hdr->rtos_enabled == 0u &&
                                             s_net.mt6630_hw_on == 0u &&
                                             *(const volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK == 0u) ? 1 : 0;
                uint32_t max_w = stale_sleep_candidate ? 4u : 100u; /* 80 ms if frozen after dram_sleep, else 2000 ms */
                for (uint32_t w = 0u; w < max_w && hdr->linux_ready != 0u; ++w) {
                    if (has_c3ldr && s5_cpu3_get_status() != S5_C3_ST_RUNNING) {
                        hdr->linux_ready = 0u;
                        net_dmb();
                        break;
                    }
                    (void)s5_fw_rtos_dly_tsk(20u);
                    net_dmb();
                    if (stale_sleep_candidate && hdr->linux_ticks != ticks0) {
                        /* CPU3 daemon is actively running teardown -> allow full 2s graceful drain */
                        stale_sleep_candidate = 0;
                        max_w = 100u;
                    }
                }
                if (hdr->linux_ready != 0u) {
                    if (hdr->rtos_enabled == 0u && hdr->linux_ticks == ticks0 &&
                        s_net.mt6630_hw_on == 0u &&
                        *(const volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK == 0u) {
                        S5_LOG("[net] recovering stale linux_ready after sleep\n");
                        hdr->linux_ready = 0u;
                        net_dmb();
                    } else {
                        if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                        S5_LOG("[net] enable busy: CPU3 still tearing down\n");
                        return S5_NET_ERR_BUSY;
                    }
                }
            }
        }
        /* If s5ldr is still reaping a prior exiting Stage-2 process (status == RUNNING
         * while linux_ready == 0) — and it was NOT legitimately pre-launched by AUTOSTART —
         * wait up to 800 ms for clean waitpid completion; if STILL RUNNING without
         * linux_ready afterward, refuse with S5_NET_ERR_BUSY rather than zeroing live SHM! */
        if (has_c3ldr && hdr->linux_ready == 0u && s5_cpu3_get_status() == S5_C3_ST_RUNNING &&
            !s5_cpu3_was_autostart_launched()) {
            for (uint32_t w = 0u; w < 40u && s5_cpu3_get_status() == S5_C3_ST_RUNNING; ++w) {
                (void)s5_fw_rtos_dly_tsk(20u);
                net_dmb();
            }
            if (s5_cpu3_get_status() == S5_C3_ST_RUNNING) {
                if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                S5_LOG("[net] enable busy: s5ldr still RUNNING prior stage2\n");
                return S5_NET_ERR_BUSY;
            }
        }
#else
        if (!has_c3ldr && !s5_cpu3_host_has_state())
            pure_shm_compat = 1;
        if (has_c3ldr && hdr->magic == S5_NET_SHM_MAGIC && hdr->linux_ready != 0u &&
            s5_cpu3_get_status() != S5_C3_ST_RUNNING) {
            hdr->linux_ready = 0u;
            net_dmb();
        }
        if (has_c3ldr && hdr->linux_ready == 0u && s5_cpu3_get_status() == S5_C3_ST_RUNNING &&
            !s5_cpu3_was_autostart_launched()) {
            if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
            return S5_NET_ERR_BUSY;
        }
#endif
        s5_mutex_lock(&s_net.tx_lock);
        for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
            s_net.listeners[i].used      = 0u;
            s_net.listeners[i].auth_req  = 0u;
            s_net.listeners[i].on_accept = 0;
            s_net.listeners[i].on_event  = 0;
            s_net.listeners[i].ctx       = 0;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
            s_net.conns[i].used       = 0u;
            s_net.conns[i].auth_state = 0u;
            s_net.conns[i].on_event   = 0;
            s_net.conns[i].ctx        = 0;
            net_conn_reset_dma_fields(&s_net.conns[i]);
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
            s_net.udps[i].used             = 0u;
            s_net.udps[i].phys_tx_inflight = 0u;
            s_net.udps[i].bound_port       = 0u;
            s_net.udps[i].on_event         = 0;
            s_net.udps[i].ctx              = 0;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i)
            net_budp_reset_slot(&s_net.budps[i]);
        s_net.c3_exec_cb  = 0;
        s_net.c3_exec_ctx = 0;
        s5_mutex_unlock(&s_net.tx_lock);
        bt_reset_owner_refs();
        s_net.cpu3_launched     = 0u;
        s_net.cpu3_seen_running = 0u;
        s_net.pure_shm_compat   = (uint8_t)pure_shm_compat;

        /* Stage optional s5_sae.ko companion LKM from S5BD bundle before publishing SHM.
         * Never call s5_cpu3_release_stage2_buf() here: an AUTOSTART launch may be in-flight! */
        uint32_t sae_phys = 0u, sae_size = 0u, sae_crc = 0u;
        net_clear_sae_hdr(hdr);
        net_free_sae_buf();
        if (has_c3ldr) {
            void *sae_buf = 0;
            if (s5_cpu3_read_entry_dram("s5_sae.ko", S5_BD_TYPE_C3_ASSET,
                                        &sae_phys, &sae_size, &sae_crc, &sae_buf) == S5_CPU3_OK) {
                s_net.sae_stage_buf = sae_buf;
            } else {
                sae_phys = 0u;
                sae_size = 0u;
                sae_crc  = 0u;
            }
        }

#ifndef S5_HOST_TEST
        /* Defensive D-Cache clean+invalidate on the cached low-VA alias (0x07A00000)
         * before writing via the uncached high-VA alias (0x87A00000). */
        s5_dcache_clean_inv(S5_NET_SHM_PHYS_ADDR - 0x80000000u, S5_NET_SHM_SIZE);
#endif

        /* Initialize shared-memory control block cleanly; publish magic & enabled LAST */
        volatile uint8_t *hb = shm;
        for (uint32_t i = 0u; i < sizeof(S5NetShmHdr); ++i) hb[i] = 0u;
        hdr->tx_cap          = S5_NET_TX_RING_CAP;
        hdr->rx_cap          = S5_NET_RX_RING_CAP;
        hdr->version         = S5_NET_SHM_VERSION;
        hdr->asset_sae_phys  = sae_phys;
        hdr->asset_sae_size  = sae_size;
        hdr->asset_sae_crc32 = sae_crc;
        hdr->debug_log       = S5_LOG_ENABLED() ? 1u : 0u;
        net_dmb();
        hdr->magic           = S5_NET_SHM_MAGIC;
        hdr->rtos_enabled    = 1u;
        net_dmb();

        if (has_c3ldr) {
            int lrc = s5_cpu3_launch_stage2("s5netd");
            if (lrc != S5_CPU3_OK) {
                hdr->rtos_enabled = 0u;
                net_clear_sae_hdr(hdr);
                net_free_staged_assets();
                if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                s_net.enabled = 0u;
                net_log_launch_err("[net] REFUSED: CPU3 s5netd hotload failed lrc=", lrc);
                return S5_NET_ERR_IO;
            }
            s_net.cpu3_launched = 1u;
            int32_t init_c3st = s5_cpu3_get_status();
            s5_cpu3_note_status(init_c3st);
            s_net.cpu3_seen_running = (init_c3st == S5_C3_ST_RUNNING) ? 1u : 0u;
            s_net.launch_tick_ms    = s5_sys_tick_ms();
        }

        s_net.zc_tx_cursor       = 0u;
        net_zc_rx_mask_clear_all();
        s_net.enable_retry_ticks = 0u;
        s_net.enable_retry_count = 0u;
        s_net.last_linux_ready   = 0u;

        /* Only kick 0xC003 ICC_ENABLE once s5netd is launched (or frozen-clock pure-SHM compat).
         * During early cold boot before "C3LD" appears, defer kicking to s5_net_poll(). */
        if (s_net.cpu3_launched || s_net.pure_shm_compat) {
            net_icc_kick(S5_NET_ICC_ENABLE);
        }
#ifndef S5_HOST_TEST
        /* Wait on real RTOS hardware ONLY when s5netd was actually launched (has_c3ldr != 0)
         * BEFORE publishing s_net.enabled=1 so concurrent tasks/uiTSK cannot race startup rollback! */
        net_dmb();
        if (has_c3ldr && hdr->linux_ready == 0u) {
            uint32_t t0 = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
            (void)s5_fw_rtos_dly_tsk(20u);
            uint32_t t1 = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
            net_dmb();
            if (hdr->linux_ready == 0u && t1 != t0) {
                for (uint32_t w = 1u; w < 100u && hdr->linux_ready == 0u; ++w) {
                    int32_t c3st = s5_cpu3_get_status();
                    s5_cpu3_note_status(c3st);
                    if (c3st == S5_C3_ST_RUNNING)
                        s_net.cpu3_seen_running = 1u;
                    if (c3st < 0) break;
                    if (w == 15u || w == 50u) net_icc_kick(S5_NET_ICC_ENABLE);
                    (void)s5_fw_rtos_dly_tsk(20u);
                    net_dmb();
                }
                if (hdr->linux_ready == 0u) {
                    hdr->rtos_enabled = 0u;
                    net_clear_sae_hdr(hdr);
                    *(volatile uint32_t *)(volatile void *)(shm + S5_NET_BOOT_MARKER_OFF) = 0u;
                    net_dmb();
                    s5_cpu3_cancel_launch();
                    if (s5_cpu3_get_status() == S5_C3_ST_RUNNING) {
                        for (uint32_t rw = 0u; rw < 25u && s5_cpu3_get_status() == S5_C3_ST_RUNNING; ++rw)
                            (void)s5_fw_rtos_dly_tsk(20u);
                    }
                    net_free_staged_assets();
                    s_net.enabled           = 0u;
                    s_net.cpu3_launched     = 0u;
                    s_net.cpu3_seen_running = 0u;
                    if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                    S5_LOG("[net] REFUSED: CPU3 s5netd failed to become ready\n");
                    return S5_NET_ERR_IO;
                }
            }
        }
#endif
        s_net.enabled = 1u;
        net_dmb();
        if (hdr->linux_ready != 0u) {
            if (s_net.cpu3_launched) {
                int32_t ready_c3st = s5_cpu3_get_status();
                s5_cpu3_note_status(ready_c3st);
                if (ready_c3st == S5_C3_ST_RUNNING)
                    s_net.cpu3_seen_running = 1u;
                s5_cpu3_mark_healthy();
            }
            net_clear_sae_hdr(hdr);
            net_free_staged_assets();
        }
        S5_LOG("[net] enabled\n");
    } else {
        /* Set disabled BEFORE sending ICC_DISABLE / waiting so ui_hook_heartbeat
         * cannot re-enter s5_net_poll() or re-send ICC_ENABLE mid-teardown! */
        s_net.enabled = 0u;
        net_dmb();
#ifndef S5_HOST_TEST
        /* Wait briefly if an in-flight s5_net_poll() is dispatching a callback */
        for (uint32_t pw = 0u; pw < 10u && s_net.poll_busy != 0u; ++pw)
            (void)s5_fw_rtos_dly_tsk(2u);
#endif
        s5_mutex_lock(&s_net.tx_lock);
        for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
            s_net.listeners[i].used      = 0u;
            s_net.listeners[i].auth_req  = 0u;
            s_net.listeners[i].on_accept = 0;
            s_net.listeners[i].on_event  = 0;
            s_net.listeners[i].ctx       = 0;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
            s_net.conns[i].used = 0u;
            s_net.conns[i].auth_state = 0u;
            s_net.conns[i].on_event = 0;
            s_net.conns[i].ctx = 0;
            net_conn_reset_dma_fields(&s_net.conns[i]);
        }
        S5NetAuthSlot *as_free = s_net.auth_slots;
        s_net.auth_slots = 0;
        for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
            s_net.udps[i].used             = 0u;
            s_net.udps[i].phys_tx_inflight = 0u;
            s_net.udps[i].bound_port       = 0u;
            s_net.udps[i].on_event         = 0;
            s_net.udps[i].ctx              = 0;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i)
            net_budp_reset_slot(&s_net.budps[i]);
        for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
            s_net.bt_listeners[i].used       = 0u;
            s_net.bt_listeners[i].owner_slot = -1;
            s_net.bt_listeners[i].on_event   = 0;
            s_net.bt_listeners[i].ctx        = 0;
        }
        s_net.c3_exec_cb  = 0;
        s_net.c3_exec_ctx = 0;
        s5_mutex_unlock(&s_net.tx_lock);
        if (as_free) s5_heap_free(as_free);
        net_zc_rx_mask_clear_all();
        s_net.last_linux_ready = 0u;
        s_net.bt_refcnt = 0u;
        bt_reset_lease_and_refs();
        uint8_t *bp = (uint8_t *)&s_net.bt_status;
        for (uint32_t i = 0u; i < sizeof(s_net.bt_status); ++i) bp[i] = 0u;
        uint32_t was_linux_ready   = hdr->linux_ready;
        int      was_cpu3_launched = (s_net.cpu3_launched != 0u) ? 1 : 0;
        hdr->rtos_enabled = 0u;
        net_clear_sae_hdr(hdr);
        /* Only send ICC_DISABLE when Linux was actually active (avoid filling global
         * icc_localbuf[8] if s5netd was never running on a non-NET base). */
        if (was_linux_ready != 0u)
            net_icc_kick(S5_NET_ICC_DISABLE);
#ifndef S5_HOST_TEST
        /* Always wait (bounded) for CPU3 s5netd to finish teardown and clear linux_ready
         * before cutting MT6630 power rail or allowing a subsequent enable() to zero SHM!
         * Break immediately if s5ldr reports s5netd already crashed/exited. */
        if (was_linux_ready != 0u) {
            uint32_t max_steps = s_net.fast_shutdown ? 25u : (s_net.mt6630_hw_on ? 150u : 25u);
            for (uint32_t w = 0u; w < max_steps; ++w) {
                net_dmb();
                if (hdr->linux_ready == 0u) break;
                if (was_cpu3_launched && s5_cpu3_is_loader_present()) {
                    int32_t c3st = s5_cpu3_get_status();
                    if (c3st < 0 || (s_net.cpu3_seen_running && c3st == S5_C3_ST_IDLE)) {
                        hdr->linux_ready = 0u;
                        net_dmb();
                        break;
                    }
                }
                (void)s5_fw_rtos_dly_tsk(20u);
            }
        }
        /* Wait for s5ldr to finish reading/reaping Stage-2 BEFORE freeing staged DRAM buffers! */
        if (!s_net.fast_shutdown && s5_cpu3_is_loader_present()) {
            if (was_cpu3_launched && !was_linux_ready && s5_cpu3_has_stage2_buf() &&
                s5_cpu3_get_status() == S5_C3_ST_IDLE) {
                for (uint32_t w = 0u; w < 10u && s5_cpu3_get_status() == S5_C3_ST_IDLE; ++w) {
                    (void)s5_fw_rtos_dly_tsk(20u);
                }
            }
            if (s5_cpu3_get_status() == S5_C3_ST_RUNNING) {
                for (uint32_t w = 0u; w < 25u && s5_cpu3_get_status() == S5_C3_ST_RUNNING; ++w) {
                    (void)s5_fw_rtos_dly_tsk(20u);
                }
            }
        }
#endif
        if (was_cpu3_launched) {
            if (!was_linux_ready) s5_cpu3_cancel_launch();
            *(volatile uint32_t *)(volatile void *)(shm + S5_NET_BOOT_MARKER_OFF) = 0u;
            net_dmb();
        }
        net_free_staged_assets();
        s_net.cpu3_launched     = 0u;
        s_net.cpu3_seen_running = 0u;
        s_net.pure_shm_compat   = 0u;
#ifndef S5_HOST_TEST
        /* CRITICAL (Issue #76): NEVER cut MT6630 power rail if CPU3 still reports linux_ready != 0!
         * Cutting power mid-SDIO/WMT teardown leaves CPU3 Linux stuck in D-state blocking power-off. */
        net_dmb();
        if (hdr->linux_ready == 0u) {
            net_mt6630_hw_power_off();
        } else {
            /* Keep mt6630_hw_on intact so a subsequent re-enable knows rail is still powered */
            S5_LOG("[net] skip MT6630 power-off (CPU3 busy)\n");
        }
#else
        net_mt6630_hw_power_off();
#endif
        s_net.fast_shutdown = 0u;
        S5_LOG("[net] disabled (0-overhead)\n");
    }
    return S5_NET_OK;
}

int s5_net_set_enabled(int enable) {
    s5_mutex_lock(&s_net.ctrl_lock);
    int rc = net_set_enabled_locked(enable);
    s5_mutex_unlock(&s_net.ctrl_lock);
    return rc;
}

void s5_net_prepare_shutdown(void) {
    s_net.fast_shutdown = 1u;
}

void s5_net_shutdown(void) {
    s5_mutex_lock(&s_net.ctrl_lock);
    s_net.enable_refcnt = 0u;
    s_net.fast_shutdown = 1u;
    if (s_net.enabled) (void)net_set_enabled_locked(0);
    s_net.fast_shutdown = 0u;
    s5_mutex_unlock(&s_net.ctrl_lock);
}

/* Strictly pure-RAM non-blocking teardown for dram_sleep (0x0644F9BE):
 * ZERO mutex locks, ZERO dly_tsk(), ZERO ICC kick, ZERO PMIC SPI IPC (CPU3 & PMIC teardown
 * already ran in core_pre_power_off_flush() while RTOS/Linux were live). */
void s5_net_shutdown_poweroff(void) {
    int clear_marker = (s_net.cpu3_launched || s5_cpu3_is_loader_present()) ? 1 : 0;
    s_net.enable_refcnt     = 0u;
    s_net.enabled           = 0u;
    s_net.fast_shutdown     = 0u;
    s_net.cpu3_launched     = 0u;
    s_net.cpu3_seen_running = 0u;
    s_net.pure_shm_compat   = 0u;
    s_net.sae_stage_buf     = 0;
    s_net.c3_exec_cb        = 0;
    s_net.c3_exec_ctx       = 0;
    net_dmb();
    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        s_net.listeners[i].used      = 0u;
        s_net.listeners[i].on_accept = 0;
        s_net.listeners[i].on_event  = 0;
        s_net.listeners[i].ctx       = 0;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        s_net.conns[i].used        = 0u;
        s_net.conns[i].auth_state  = 0u;
        s_net.conns[i].on_event    = 0;
        s_net.conns[i].ctx         = 0;
        net_conn_reset_dma_fields(&s_net.conns[i]);
    }
    s_net.auth_slots = 0;
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
        s_net.udps[i].used             = 0u;
        s_net.udps[i].phys_tx_inflight = 0u;
        s_net.udps[i].bound_port       = 0u;
        s_net.udps[i].on_event         = 0;
        s_net.udps[i].ctx              = 0;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i)
        net_budp_reset_slot(&s_net.budps[i]);
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
        s_net.bt_listeners[i].used       = 0u;
        s_net.bt_listeners[i].owner_slot = -1;
        s_net.bt_listeners[i].on_event   = 0;
        s_net.bt_listeners[i].ctx        = 0;
    }
    net_zc_rx_mask_clear_all();
    s_net.last_linux_ready    = 0u;
    s_net.bt_refcnt           = 0u;
    bt_reset_lease_and_refs();
    uint8_t *bp = (uint8_t *)&s_net.bt_status;
    for (uint32_t i = 0u; i < sizeof(s_net.bt_status); ++i) bp[i] = 0u;
    volatile uint8_t *shm = net_shm_base();
    if (shm) {
        S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
        if (hdr->magic == S5_NET_SHM_MAGIC) {
            hdr->rtos_enabled    = 0u;
            hdr->asset_sae_phys  = 0u;
            hdr->asset_sae_size  = 0u;
            hdr->asset_sae_crc32 = 0u;
        }
        if (clear_marker) {
            *(volatile uint32_t *)(volatile void *)(shm + S5_NET_BOOT_MARKER_OFF) = 0u;
        }
        net_dmb();
    }
}

int s5_net_is_enabled(void) {
    return (int)s_net.enabled;
}

int s5_net_get_status(S5NetStatus *out) {
    if (!out) return S5_NET_ERR_INVAL;
    uint8_t *p = (uint8_t *)out;
    for (uint32_t i = 0u; i < sizeof(*out); ++i) p[i] = 0u;

    out->enabled = s_net.enabled;
    if (!s_net.enabled) return s_net.no_daemon ? S5_NET_ERR_NO_DAEMON : S5_NET_OK;

    volatile uint8_t *shm = net_shm_base();
    if (!shm) return S5_NET_ERR_IO;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    net_dmb();
    out->linux_ready = (uint8_t)(hdr->linux_ready != 0u);
    out->wifi_up     = (uint8_t)(hdr->wifi_up != 0u);
    out->ipv4_be     = hdr->ipv4_be;
    out->tx_bytes    = hdr->tx_bytes;
    out->rx_bytes    = hdr->rx_bytes;
    for (uint32_t i = 0u; i < sizeof(out->if_name) - 1u; ++i) {
        out->if_name[i] = hdr->if_name[i];
        if (!hdr->if_name[i]) break;
    }
    uint8_t active = 0u;
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i)
        if (s_net.conns[i].used) active++;
    out->active_conns = active;
    return S5_NET_OK;
}

int s5_net_get_sta_info(S5NetStaInfo *out) {
    if (!out) return S5_NET_ERR_INVAL;
    uint8_t *p = (uint8_t *)out;
    for (uint32_t i = 0u; i < sizeof(*out); ++i) p[i] = 0u;
    if (!s_net.enabled) return s_net.no_daemon ? S5_NET_ERR_NO_DAEMON : S5_NET_OK;

    volatile uint8_t *shm = net_shm_base();
    if (!shm) return S5_NET_ERR_IO;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    net_dmb();
    out->sta_state     = hdr->sta_state;
    out->sta_err       = hdr->sta_err;
    out->sta_rssi      = hdr->sta_rssi;
    out->sta_band      = hdr->sta_band;
    out->sta_freq_mhz  = hdr->sta_freq_mhz;
    out->sta_link_mbps = hdr->sta_link_mbps;
    for (uint32_t i = 0u; i < sizeof(out->sta_ssid) - 1u; ++i) {
        out->sta_ssid[i] = hdr->sta_ssid[i];
        if (!hdr->sta_ssid[i]) break;
    }
    return S5_NET_OK;
}

void s5_net_set_wifi_scan_cb(s5_net_wifi_scan_cb cb, void *ctx) {
    s5_mutex_lock(&s_net.tx_lock);
    s_net.wifi_scan_cb  = cb;
    s_net.wifi_scan_ctx = ctx;
    s5_mutex_unlock(&s_net.tx_lock);
}

int s5_net_get_entropy(uint8_t out32[32]) {
    if (!out32) return S5_NET_ERR_INVAL;
    volatile uint8_t *shm = net_shm_base();
    if (!shm) {
        s5_auth_zero(out32, 32u);
        return S5_NET_ERR_DISABLED;
    }
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    for (uint32_t tries = 0u; tries < 3u; ++tries) {
        net_dmb();
        uint32_t s1 = hdr->entropy_seq;
        if (hdr->magic != S5_NET_SHM_MAGIC || s1 == 0u) {
            s5_auth_zero(out32, 32u);
            return S5_NET_ERR_DISABLED;
        }
        if ((s1 & 1u) != 0u) continue; /* Writer in progress (odd/even seqlock) */
        net_dmb();
        for (uint32_t i = 0u; i < 32u; ++i) out32[i] = hdr->entropy[i];
        net_dmb();
        if (hdr->entropy_seq == s1)
            return S5_NET_OK;
    }
    s5_auth_zero(out32, 32u);
    return S5_NET_ERR_DISABLED;
}

/* Auth-exempt plugins handle their own protocol authentication before executing commands:
 *   - lumixlab.s5p : LUMIX Lab HTTP/HTTPS pairing flow
 *   - netssh.s5p   : S5Wire v2.0 S5_FRM_AUTH via Core S5SysSvc::auth_verify_secret + lockout */
static int net_is_auth_exempt_name(const char *name) {
    static const char *const k_exempt[2] = { "lumixlab.s5p", "netssh.s5p" };
    if (!name) return 0;
    for (uint32_t e = 0u; e < 2u; ++e) {
        const char *ref = k_exempt[e];
        int match = 1;
        for (uint32_t i = 0u; ; ++i) {
            char a = name[i];
            char b = ref[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
            if (a != b) { match = 0; break; }
            if (b == '\0') break;
        }
        if (match) return 1;
    }
    return 0;
}

static int net_auth_ensure_slots(void) {
    s5_mutex_lock(&s_net.tx_lock);
    if (s_net.auth_slots) {
        s5_mutex_unlock(&s_net.tx_lock);
        return 0;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    S5NetAuthSlot *p = (S5NetAuthSlot *)s5_heap_alloc((uint32_t)(S5_NET_INBOUND_MAX * sizeof(S5NetAuthSlot)), 4u);
    if (!p) return -1;
    for (uint32_t i = 0u; i < (uint32_t)(S5_NET_INBOUND_MAX * sizeof(S5NetAuthSlot)); ++i)
        ((uint8_t *)p)[i] = 0u;
    int free_p = 0;
    s5_mutex_lock(&s_net.tx_lock);
    if (s_net.auth_slots) free_p = 1;
    else s_net.auth_slots = p;
    s5_mutex_unlock(&s_net.tx_lock);
    if (free_p) s5_heap_free(p);
    return 0;
}

static int net_tcp_listen_impl(uint16_t port, uint32_t flags,
                               s5_net_accept_cb on_accept, s5_net_event_cb on_event,
                               void *ctx, uintptr_t ret_pc) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (port == 0u || !on_event) return S5_NET_ERR_INVAL;

    int32_t owner = bt_resolve_caller_owner(ret_pc);
#ifndef S5_HOST_TEST
    if (owner < 0)
        owner = s5_plugin_find_owner_by_pc((uintptr_t)on_event & ~(uintptr_t)1u);
    if (owner < 0 && on_accept)
        owner = s5_plugin_find_owner_by_pc((uintptr_t)on_accept & ~(uintptr_t)1u);
#endif
    uint8_t auth_req = 1u;
    if (!(flags & S5_NET_LISTEN_F_REQUIRE_AUTH)) {
        if (owner < 0 && (flags & S5_NET_LISTEN_F_NO_AUTH)) {
            auth_req = 0u;
        } else if (owner >= 0 && (uint32_t)owner < S5_PLUGIN_MAX_COUNT &&
                   net_is_auth_exempt_name(g_plugin_ledger.records[owner].name)) {
            auth_req = 0u;
        }
    }
    if (auth_req) {
        if (net_auth_ensure_slots() != 0)
            return S5_NET_ERR_FULL;
        s5_auth_prewarm();
    }

    int32_t slot = -1;
    int need_kick = 0;
    int rc = S5_NET_ERR_FULL;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        if (!s_net.listeners[i].used) { slot = (int32_t)i; break; }
    }
    if (slot >= 0) {
        s_net.listeners[slot].used      = 1u;
        s_net.listeners[slot].auth_req  = auth_req;
        s_net.listeners[slot].port      = port;
        s_net.listeners[slot].on_accept = on_accept;
        s_net.listeners[slot].on_event  = on_event;
        s_net.listeners[slot].ctx       = ctx;

        S5NetListenReq req;
        req.port    = port;
        req.backlog = 16u;
        rc = net_tx_push2_locked(shm, S5_NET_MSG_LISTEN_REQ, slot,
                                 &req, (uint16_t)sizeof(req), 0, 0u, &need_kick);
        if (rc != S5_NET_OK) {
            s_net.listeners[slot].used      = 0u;
            s_net.listeners[slot].auth_req  = 0u;
            s_net.listeners[slot].on_accept = 0;
            s_net.listeners[slot].on_event  = 0;
            s_net.listeners[slot].ctx       = 0;
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (slot < 0) return S5_NET_ERR_FULL;
    if (rc != S5_NET_OK) return rc;
    if (need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return slot;
}

int s5_net_tcp_listen(uint16_t port, s5_net_accept_cb on_accept, s5_net_event_cb on_event, void *ctx) {
    return net_tcp_listen_impl(port, 0u, on_accept, on_event, ctx,
                               (uintptr_t)__builtin_return_address(0));
}

int s5_net_tcp_listen_ex(uint16_t port, uint32_t flags,
                         s5_net_accept_cb on_accept, s5_net_event_cb on_event, void *ctx) {
    return net_tcp_listen_impl(port, flags, on_accept, on_event, ctx,
                               (uintptr_t)__builtin_return_address(0));
}

static inline void net_cb_publish_locked(const void *cb);
static inline void net_cb_clear(void);

static int net_auth_send_ack(int32_t cid, uint8_t type, uint32_t retry_sec) {
    uint8_t ack[S5_NET_LATH_ACK_LEN];
    ack[0] = 'L'; ack[1] = 'A'; ack[2] = 'T'; ack[3] = 'H';
    ack[4] = 1u;
    ack[5] = type;
    ack[6] = (uint8_t)(retry_sec & 0xFFu);
    ack[7] = (uint8_t)((retry_sec >> 8) & 0xFFu);
    return net_tx_push(S5_NET_MSG_SEND_DATA, cid, ack, S5_NET_LATH_ACK_LEN);
}

static void net_auth_drop_conn(int32_t cid, uint8_t send_type, uint32_t retry_sec) {
    if (send_type != 0u)
        (void)net_auth_send_ack(cid, send_type, retry_sec);
    s5_mutex_lock(&s_net.tx_lock);
    if (cid >= 0 && (uint32_t)cid < S5_NET_INBOUND_MAX && s_net.conns[cid].auth_state == 1u) {
        s_net.conns[cid].used       = 0u;
        s_net.conns[cid].auth_state = 0u;
        s_net.conns[cid].on_event   = 0;
        s_net.conns[cid].ctx        = 0;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, cid, 0, 0u);
}

static int net_auth_maybe_revoke_conn(int32_t cid) {
    if (cid < 0 || (uint32_t)cid >= S5_NET_INBOUND_MAX) return 0;
    uint32_t cur_ep = s5_auth_get_epoch();
    s5_net_event_cb cb = 0;
    void *ctx = 0;
    int revoked = 0;
    s5_mutex_lock(&s_net.tx_lock);
    if (s_net.enabled && s_net.auth_slots &&
        s_net.conns[cid].used && s_net.conns[cid].auth_state == 2u &&
        s_net.auth_slots[cid].auth_epoch != cur_ep) {
        cb  = s_net.conns[cid].on_event;
        ctx = s_net.conns[cid].ctx;
        net_cb_publish_locked((const void *)cb);
        s_net.conns[cid].used       = 0u;
        s_net.conns[cid].auth_state = 0u;
        revoked = 1;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (revoked) {
        (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, cid, 0, 0u);
        if (cb) { cb(ctx, cid, S5_NET_EV_CLOSED, 0, 0u); net_cb_clear(); }
    }
    return revoked;
}

static void net_auth_handle_rx(int32_t cid, const uint8_t *data, uint32_t len) {
    if (cid < 0 || (uint32_t)cid >= S5_NET_INBOUND_MAX || !data || len == 0u) return;

    uint32_t need = 0u, consumed = 0u, snap_start = 0u;
    int8_t   snap_lid = -1;
    int      bad = 0, ready = 0;
    uint8_t  snonce[S5_AUTH_NONCE_LEN];
    uint8_t  cnonce[S5_AUTH_NONCE_LEN];
    uint8_t  proof[S5_AUTH_PROOF_LEN];

    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.conns[cid].used || s_net.conns[cid].auth_state != 1u || !s_net.auth_slots) {
        s5_mutex_unlock(&s_net.tx_lock);
        return;
    }
    S5NetAuthSlot *as = &s_net.auth_slots[cid];
    if (as->rx_len >= S5_NET_LATH_PROOF_LEN) {
        bad = 1;
    } else {
        need = (uint32_t)S5_NET_LATH_PROOF_LEN - (uint32_t)as->rx_len;
        consumed = (len < need) ? len : need;
        for (uint32_t i = 0u; i < consumed; ++i)
            as->rx[as->rx_len + i] = data[i];
        as->rx_len = (uint8_t)(as->rx_len + consumed);
        if (as->rx_len >= 4u &&
            (as->rx[0] != 'L' || as->rx[1] != 'A' || as->rx[2] != 'T' || as->rx[3] != 'H')) {
            bad = 1;
        } else if (as->rx_len >= S5_NET_LATH_PROOF_LEN) {
            if (as->rx[4] != 1u || as->rx[5] != 0x02u) {
                bad = 1;
            } else {
                ready      = 1;
                snap_lid   = as->lid;
                snap_start = as->start_ms;
                for (uint32_t i = 0u; i < S5_AUTH_NONCE_LEN; ++i) {
                    snonce[i] = as->nonce[i];
                    cnonce[i] = as->rx[8u + i];
                }
                for (uint32_t i = 0u; i < S5_AUTH_PROOF_LEN; ++i)
                    proof[i] = as->rx[24u + i];
            }
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);

    if (bad) {
        net_auth_drop_conn(cid, 0x03u, 0u);
        return;
    }
    if (!ready) return;

    uint32_t retry_sec = 0u;
    uint32_t ep_snap = s5_auth_get_epoch();
    int rc = s5_auth_verify(S5_AUTH_XPORT_TCP, snonce, cnonce, proof, &retry_sec);
    s5_auth_zero(proof, S5_AUTH_PROOF_LEN);

    if (rc != S5_AUTH_OK) {
        net_auth_drop_conn(cid, (rc == S5_AUTH_ERR_LOCKED) ? 0x04u : 0x03u, retry_sec);
        return;
    }

    s5_net_accept_cb acc_cb = 0;
    s5_net_event_cb  ev_cb  = 0;
    void            *ev_ctx = 0;
    uint32_t         peer_ip = 0u;
    uint16_t         peer_port = 0u;
    int              promoted = 0;

    s5_mutex_lock(&s_net.tx_lock);
    if (s_net.conns[cid].used && s_net.conns[cid].auth_state == 1u &&
        s_net.auth_slots && s_net.auth_slots[cid].lid == snap_lid &&
        s_net.auth_slots[cid].start_ms == snap_start &&
        snap_lid >= 0 && (uint32_t)snap_lid < S5_NET_MAX_LISTENERS &&
        s_net.listeners[snap_lid].used &&
        s_net.listeners[snap_lid].on_event == s_net.conns[cid].on_event &&
        s_net.listeners[snap_lid].ctx == s_net.conns[cid].ctx &&
        s5_auth_get_epoch() == ep_snap) {
        s_net.conns[cid].auth_state     = 2u;
        s_net.auth_slots[cid].auth_epoch = ep_snap;
        acc_cb    = s_net.listeners[snap_lid].on_accept;
        ev_cb     = s_net.conns[cid].on_event;
        ev_ctx    = s_net.conns[cid].ctx;
        peer_ip   = s_net.auth_slots[cid].peer_ip;
        peer_port = s_net.auth_slots[cid].peer_port;
        net_cb_publish_locked((const void *)(acc_cb ? (const void *)acc_cb : (const void *)ev_cb));
        promoted = 1;
    } else if (s_net.conns[cid].used && s_net.conns[cid].auth_state == 1u &&
               s_net.auth_slots && s_net.auth_slots[cid].lid == snap_lid &&
               s_net.auth_slots[cid].start_ms == snap_start) {
        s_net.conns[cid].used       = 0u;
        s_net.conns[cid].auth_state = 0u;
        s_net.conns[cid].on_event   = 0;
        s_net.conns[cid].ctx        = 0;
    }
    s5_mutex_unlock(&s_net.tx_lock);

    if (!promoted) {
        (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, cid, 0, 0u);
        return;
    }
    if (net_auth_send_ack(cid, 0x00u, 0u) != S5_NET_OK) {
        s5_mutex_lock(&s_net.tx_lock);
        if (s_net.conns[cid].used && s_net.conns[cid].auth_state == 2u) {
            s_net.conns[cid].used       = 0u;
            s_net.conns[cid].auth_state = 0u;
            s_net.conns[cid].on_event   = 0;
            s_net.conns[cid].ctx        = 0;
        }
        s5_mutex_unlock(&s_net.tx_lock);
        net_cb_clear();
        (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, cid, 0, 0u);
        return;
    }
    if (acc_cb) acc_cb(ev_ctx, (int32_t)snap_lid, cid, peer_ip, peer_port);
    if (len > consumed && ev_cb) {
        s5_mutex_lock(&s_net.tx_lock);
        int still_open = (s_net.conns[cid].used && s_net.conns[cid].auth_state == 2u) ? 1 : 0;
        s5_mutex_unlock(&s_net.tx_lock);
        if (still_open)
            ev_cb(ev_ctx, cid, S5_NET_EV_DATA, data + consumed, len - consumed);
    }
    net_cb_clear();
}

int s5_net_tcp_unlisten(int32_t listener_id) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (listener_id < 0 || (uint32_t)listener_id >= S5_NET_MAX_LISTENERS)
        return S5_NET_ERR_NOT_FOUND;

    int need_kick = 0;
    int rc = S5_NET_ERR_NOT_FOUND;
    s5_mutex_lock(&s_net.tx_lock);
    if (s_net.listeners[listener_id].used) {
        s5_net_event_cb ev_cb = s_net.listeners[listener_id].on_event;
        void *ev_ctx = s_net.listeners[listener_id].ctx;
        s_net.listeners[listener_id].used      = 0u;
        s_net.listeners[listener_id].auth_req  = 0u;
        s_net.listeners[listener_id].on_accept = 0;
        s_net.listeners[listener_id].on_event  = 0;
        s_net.listeners[listener_id].ctx       = 0;
        /* Close any pending unaccepted LATH connections and clear callbacks on closed slots
         * (keeping DMA completion callbacks intact). */
        for (uint32_t i = 0u; i < S5_NET_INBOUND_MAX; ++i) {
            if (s_net.conns[i].used && s_net.conns[i].auth_state == 1u &&
                s_net.auth_slots && s_net.auth_slots[i].lid == (int8_t)listener_id) {
                s_net.conns[i].used       = 0u;
                s_net.conns[i].auth_state = 0u;
                s_net.conns[i].on_event   = 0;
                s_net.conns[i].ctx        = 0;
                (void)net_tx_push2_locked(shm, S5_NET_MSG_CLOSE_CONN, (int32_t)i,
                                          0, 0u, 0, 0u, &need_kick);
            } else if (!s_net.conns[i].used &&
                       s_net.conns[i].phys_tx_inflight == 0u &&
                       !s_net.conns[i].rx_phys_active &&
                       s_net.conns[i].on_event == ev_cb && s_net.conns[i].ctx == ev_ctx) {
                s_net.conns[i].on_event = 0;
                s_net.conns[i].ctx      = 0;
            }
        }
        rc = net_tx_push2_locked(shm, S5_NET_MSG_LISTEN_CLOSE, listener_id,
                                 0, 0u, 0, 0u, &need_kick);
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return rc;
}

int s5_net_tcp_connect(uint32_t ipv4_be, uint16_t port, s5_net_event_cb on_event, void *ctx) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (port == 0u || !on_event) return S5_NET_ERR_INVAL;

    S5NetConnectReq req;
    req.ipv4_be  = ipv4_be;
    req.port     = port;
    req.reserved = 0u;

    int32_t cid = -1;
    int need_kick = 0;
    int rc = S5_NET_ERR_FULL;
    /* Outbound RTOS connects own slots S5_NET_OUTBOUND_BASE..S5_NET_MAX_CONNS-1;
     * skip slots still awaiting trailing SEND_PHYS / RECV_PHYS DMA completions. */
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    for (uint32_t i = S5_NET_OUTBOUND_BASE; i < S5_NET_MAX_CONNS; ++i) {
        if (!s_net.conns[i].used && !s_net.conns[i].rx_phys_active &&
            s_net.conns[i].phys_tx_inflight == 0u) {
            cid = (int32_t)i;
            s_net.conns[cid].used     = 1u;
            s_net.conns[cid].on_event = on_event;
            s_net.conns[cid].ctx      = ctx;
            net_conn_reset_dma_fields(&s_net.conns[cid]);
            rc = net_tx_push2_locked(shm, S5_NET_MSG_CONNECT_REQ, cid,
                                     &req, (uint16_t)sizeof(req), 0, 0u, &need_kick);
            if (rc != S5_NET_OK) {
                s_net.conns[cid].used     = 0u;
                s_net.conns[cid].on_event = 0;
                s_net.conns[cid].ctx      = 0;
            }
            break;
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (cid < 0) return S5_NET_ERR_FULL;
    if (rc != S5_NET_OK) return rc;
    if (need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return cid;
}

int s5_net_tcp_send(int32_t conn_id, const void *data, uint32_t len) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (conn_id < 0 || (uint32_t)conn_id >= S5_NET_MAX_CONNS)
        return S5_NET_ERR_NOT_FOUND;
    if (!data && len > 0u) return S5_NET_ERR_INVAL;

    /* Hold tx_lock across headroom check + whole chunk sequence so concurrent
     * callers can never interleave or split encrypted TLS/SSH records! */
    volatile uint8_t *shm = net_shm_base();
    if (!shm) return S5_NET_ERR_IO;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    uint32_t cap = hdr->tx_cap;
    if (cap == 0u || cap > S5_NET_TX_RING_CAP) return S5_NET_ERR_IO;
    if (len >= cap) return S5_NET_ERR_FULL;
    uint32_t needed = 0u;
    for (uint32_t rem = len; rem > 0u; ) {
        uint32_t c = (rem > S5_NET_MAX_FRAME_PAYLOAD) ? S5_NET_MAX_FRAME_PAYLOAD : rem;
        needed += (uint32_t)sizeof(S5NetFrameHdr) + ((c + 3u) & ~3u);
        rem -= c;
    }
    int need_kick = 0;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (!s_net.conns[conn_id].used || s_net.conns[conn_id].auth_state == 1u) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_NOT_FOUND;
    }
    uint32_t head = hdr->tx_head;
    uint32_t tail = hdr->tx_tail;
    net_dmb();
    if (head >= cap || tail >= cap || net_ring_free(head, tail, cap) < needed) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_FULL;
    }

    const uint8_t *p = (const uint8_t *)data;
    uint32_t sent = 0u;
    while (sent < len) {
        uint32_t chunk = len - sent;
        if (chunk > S5_NET_MAX_FRAME_PAYLOAD) chunk = S5_NET_MAX_FRAME_PAYLOAD;
        int rc = net_tx_push2_locked(shm, S5_NET_MSG_SEND_DATA, conn_id,
                                     p + sent, (uint16_t)chunk, 0, 0u, &need_kick);
        if (rc != S5_NET_OK) {
            s5_mutex_unlock(&s_net.tx_lock);
            if (need_kick) net_icc_kick(S5_NET_ICC_KICK);
            return (sent > 0u) ? (int)sent : rc;
        }
        sent += chunk;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return (int)sent;
}

int s5_net_tcp_close(int32_t conn_id) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (conn_id < 0 || (uint32_t)conn_id >= S5_NET_MAX_CONNS)
        return S5_NET_ERR_NOT_FOUND;
    /* Keep rx_phys_active/va/len/token & phys_tx_inflight intact across close so trailing
     * CPU3 SEND_PHYS_DONE / RECV_PHYS_DONE still invalidate cache and notify the DMA owner. */
    int need_kick = 0;
    int rc = S5_NET_ERR_NOT_FOUND;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        rc = S5_NET_ERR_DISABLED;
    } else if (s_net.conns[conn_id].used && s_net.conns[conn_id].auth_state != 1u) {
        s_net.conns[conn_id].used       = 0u;
        s_net.conns[conn_id].auth_state = 0u;
        rc = net_tx_push2_locked(shm, S5_NET_MSG_CLOSE_CONN, conn_id,
                                 0, 0u, 0, 0u, &need_kick);
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return rc;
}

int s5_net_udp_open(uint16_t local_port, uint32_t flags, s5_net_udp_cb on_event, void *ctx) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (!on_event) return S5_NET_ERR_INVAL;

    int32_t uid = -1;
    int need_kick = 0;
    int rc = S5_NET_ERR_FULL;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
        if (!s_net.udps[i].used && s_net.udps[i].phys_tx_inflight == 0u) {
            uid = (int32_t)i;
            break;
        }
    }
    if (uid >= 0) {
        s_net.udps[uid].used             = 1u;
        s_net.udps[uid].phys_tx_inflight = 0u;
        s_net.udps[uid].bound_port       = local_port;
        s_net.udps[uid].on_event         = on_event;
        s_net.udps[uid].ctx              = ctx;

        S5NetUdpOpenReq req;
        req.local_port = local_port;
        req.flags      = (uint16_t)(flags & 0xFFFFu);
        rc = net_tx_push2_locked(shm, S5_NET_MSG_UDP_OPEN, uid,
                                 &req, (uint16_t)sizeof(req), 0, 0u, &need_kick);
        if (rc != S5_NET_OK) {
            s_net.udps[uid].used       = 0u;
            s_net.udps[uid].bound_port = 0u;
            s_net.udps[uid].on_event   = 0;
            s_net.udps[uid].ctx        = 0;
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (uid < 0) return S5_NET_ERR_FULL;
    if (rc != S5_NET_OK) return rc;
    if (need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return uid;
}

int s5_net_udp_sendto(int32_t udp_id, uint32_t peer_ipv4_be, uint16_t peer_port,
                      const void *data, uint32_t len) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (udp_id < 0 || (uint32_t)udp_id >= S5_NET_MAX_UDP)
        return S5_NET_ERR_NOT_FOUND;
    if (peer_port == 0u || len > S5_NET_MAX_UDP_PAYLOAD || (!data && len > 0u))
        return S5_NET_ERR_INVAL;

    S5NetUdpDgramHdr dh;
    dh.peer_ipv4_be = peer_ipv4_be;
    dh.peer_port    = peer_port;
    dh.flags        = 0u;
    int need_kick = 0;
    int rc;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        rc = S5_NET_ERR_DISABLED;
    } else if (!s_net.udps[udp_id].used) {
        rc = S5_NET_ERR_NOT_FOUND;
    } else {
        rc = net_tx_push2_locked(shm, S5_NET_MSG_UDP_SEND, udp_id,
                                 &dh, (uint16_t)sizeof(dh), data, (uint16_t)len, &need_kick);
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return (rc == S5_NET_OK) ? (int)len : rc;
}

int s5_net_udp_close(int32_t udp_id) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (udp_id < 0 || (uint32_t)udp_id >= S5_NET_MAX_UDP)
        return S5_NET_ERR_NOT_FOUND;
    int need_kick = 0;
    int rc = S5_NET_ERR_NOT_FOUND;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        rc = S5_NET_ERR_DISABLED;
    } else if (s_net.udps[udp_id].used) {
        s_net.udps[udp_id].used       = 0u;
        s_net.udps[udp_id].bound_port = 0u;
        if (s_net.udps[udp_id].phys_tx_inflight == 0u) {
            s_net.udps[udp_id].on_event = 0;
            s_net.udps[udp_id].ctx      = 0;
        }
        rc = net_tx_push2_locked(shm, S5_NET_MSG_UDP_CLOSE, udp_id,
                                 0, 0u, 0, 0u, &need_kick);
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return rc;
}

uint16_t s5_net_udp_get_port(int32_t udp_id) {
    if (!s_net.enabled || udp_id < 0 || (uint32_t)udp_id >= S5_NET_MAX_UDP || !s_net.udps[udp_id].used)
        return 0u;
    return s_net.udps[udp_id].bound_port;
}

int s5_net_wifi_ctrl(const S5NetWifiCtrlReq *req) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (!req || req->mode > S5_NET_WIFI_MODE_PERF) return S5_NET_ERR_INVAL;
    if (req->mode == S5_NET_WIFI_MODE_AP ||
        req->mode == S5_NET_WIFI_MODE_STA ||
        req->mode == S5_NET_WIFI_MODE_SCAN) {
#ifndef S5_HOST_TEST
        /* Do not trample active stock Panasonic Wi-Fi/BT if stock netmw already holds MT6630 */
        if (!s_net.mt6630_hw_on && *(const volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK != 0u)
            return S5_NET_ERR_BUSY;
#endif
        net_mt6630_hw_power_on();
    }
    return net_tx_push(S5_NET_MSG_WIFI_CTRL, 0, req, (uint16_t)sizeof(*req));
}

static int net_phys_range_allowed(uint32_t pa, uint32_t len, int is_write) {
    if (len == 0u || len > S5_NET_SEND_PHYS_MAX_LEN) return 0;
    if (is_write) {
        if ((pa & 63u) != 0u) return 0;
    } else {
        if ((pa & 31u) != 0u) return 0;
    }
    uint32_t end = pa + len;
    if (end <= pa) return 0; /* 32-bit wrap */
    /* Red Line #3: NEVER touch 20_osdover (0x0F000000..0x0F9FFFFF -> phys 0x8F000000..0x8F9FFFFF) */
    if (pa < 0x8FA00000u && end > 0x8F000000u) return 0;
#ifndef S5_HOST_TEST
    if (is_write && pa < 0xC0000000u && s5_addr_is_protected(pa - 0x80000000u, len))
        return 0;
#endif
    /* 1. PB3 heap fallback cave (strictly after s5_net 384K SHM @ 0x87A00000..0x87A5FFFF) */
    if (pa >= 0x87A60000u && end <= 0x87EE7000u) return 1;
    if (!is_write) {
        /* 2a. Bank-0 RTOS data / OSD (READ-ONLY) */
        if (pa >= 0x88A67000u && end <= 0x8F000000u) return 1;
        if (pa >= 0x8FA00000u && end <= 0xC0000000u) return 1;
    } else {
        /* 2b. Managed Bank-0 s5_heap DRAM strictly above 20_osdover (>= 0x8FC00000) */
        if (pa >= (S5_MM_DRAM_ALLOC_LO | 0x80000000u) && end <= 0xC0000000u) return 1;
    }
    /* 3. Bank-1 High DRAM (dram_alloc >= 0x40000000 -> phys 0xC0000000..0xFFFE0000) */
    if (pa >= 0xC0000000u && end <= 0xFFFE0000u) return 1;
    return 0;
}

int s5_net_send_phys(int32_t handle, const S5NetSendPhysDesc *desc) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (!desc || desc->len == 0u || desc->len > S5_NET_SEND_PHYS_MAX_LEN) return S5_NET_ERR_INVAL;
    if ((desc->phys_addr & 31u) != 0u) return S5_NET_ERR_INVAL;
    if (desc->proto == S5_NET_ZC_PROTO_TCP) {
        if (handle < 0 || (uint32_t)handle >= S5_NET_MAX_CONNS)
            return S5_NET_ERR_NOT_FOUND;
    } else if (desc->proto == S5_NET_ZC_PROTO_UDP) {
        if (handle < 0 || (uint32_t)handle >= S5_NET_MAX_UDP)
            return S5_NET_ERR_NOT_FOUND;
        if (desc->peer_port == 0u) return S5_NET_ERR_INVAL;
    } else {
        return S5_NET_ERR_INVAL;
    }

    /* Normalize RTOS Low-VA Bank-0 (0x07A6../0x08A6..0x3FFF) and Bank-1 DRAM offsets
     * (0x4000..0x6FFF -> bus PA 0xC000..0xEFFF) to MN2WS0310 physical bus DRAM address
     * (0x80000000..0xFFFE0000) for CPU3 /dev/mem.
     * Hard-reject 0x70000000..0x7FFFFFFF (on-chip SRAM / GIC / MMIO). */
    uint32_t raw_addr = desc->phys_addr;
    if (raw_addr >= 0x70000000u && raw_addr < 0x80000000u) return S5_NET_ERR_INVAL;
    if (raw_addr < 0x70000000u && (raw_addr + desc->len < raw_addr || raw_addr + desc->len > 0x70000000u))
        return S5_NET_ERR_INVAL;
    uint32_t bus_pa   = (raw_addr < 0x70000000u) ? (raw_addr | 0x80000000u) : raw_addr;
    if (!net_phys_range_allowed(bus_pa, desc->len, 0)) return S5_NET_ERR_INVAL;

#ifndef S5_HOST_TEST
    /* Flush RTOS L1/L2 D-Cache for Bank-0 DRAM whether caller passed cached Low-VA (0x07..0x3F)
     * or Bank-0 Bus PA (0x87..0xBF)! Bank-1 (0xC0..0xFF) is Normal Non-Cacheable (cache_va == 0). */
    uint32_t cache_va = net_bus_pa_to_cache_va(bus_pa);
    if (cache_va != 0u)
        s5_dcache_clean(cache_va, desc->len);
#endif
    S5NetSendPhysDesc out = *desc;
    out.phys_addr = bus_pa;
    net_dmb();
    int need_kick = 0;
    int rc;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (desc->proto == S5_NET_ZC_PROTO_TCP) {
        if (!s_net.conns[handle].used || s_net.conns[handle].auth_state == 1u) {
            s5_mutex_unlock(&s_net.tx_lock);
            return S5_NET_ERR_NOT_FOUND;
        }
        if (s_net.conns[handle].phys_tx_inflight >= 255u) {
            s5_mutex_unlock(&s_net.tx_lock);
            return S5_NET_ERR_BUSY;
        }
        s_net.conns[handle].phys_tx_inflight++;
        rc = net_tx_push2_locked(shm, S5_NET_MSG_SEND_PHYS, handle,
                                 &out, (uint16_t)sizeof(out), 0, 0u, &need_kick);
        if (rc != S5_NET_OK && s_net.conns[handle].phys_tx_inflight > 0u)
            s_net.conns[handle].phys_tx_inflight--;
    } else {
        if (!s_net.udps[handle].used) {
            s5_mutex_unlock(&s_net.tx_lock);
            return S5_NET_ERR_NOT_FOUND;
        }
        if (s_net.udps[handle].phys_tx_inflight >= 255u) {
            s5_mutex_unlock(&s_net.tx_lock);
            return S5_NET_ERR_BUSY;
        }
        s_net.udps[handle].phys_tx_inflight++;
        rc = net_tx_push2_locked(shm, S5_NET_MSG_SEND_PHYS, handle,
                                 &out, (uint16_t)sizeof(out), 0, 0u, &need_kick);
        if (rc != S5_NET_OK && s_net.udps[handle].phys_tx_inflight > 0u)
            s_net.udps[handle].phys_tx_inflight--;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return rc;
}

int s5_net_recv_phys(int32_t conn_id, const S5NetRecvPhysDesc *desc) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (!desc || desc->max_len == 0u || desc->max_len > S5_NET_SEND_PHYS_MAX_LEN) return S5_NET_ERR_INVAL;
    if ((desc->phys_addr & 63u) != 0u) return S5_NET_ERR_INVAL;
    if (conn_id < 0 || (uint32_t)conn_id >= S5_NET_MAX_CONNS)
        return S5_NET_ERR_NOT_FOUND;

    uint32_t raw_addr = desc->phys_addr;
    if (raw_addr >= 0x70000000u && raw_addr < 0x80000000u) return S5_NET_ERR_INVAL;
    if (raw_addr < 0x70000000u && (raw_addr + desc->max_len < raw_addr || raw_addr + desc->max_len > 0x70000000u))
        return S5_NET_ERR_INVAL;
    uint32_t bus_pa = (raw_addr < 0x70000000u) ? (raw_addr | 0x80000000u) : raw_addr;
    if (!net_phys_range_allowed(bus_pa, desc->max_len, 1)) return S5_NET_ERR_INVAL;
    uint32_t cache_va = net_bus_pa_to_cache_va(bus_pa);

    S5NetRecvPhysDesc out = *desc;
    out.phys_addr = bus_pa;
    int need_kick = 0;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (!s_net.conns[conn_id].used || s_net.conns[conn_id].auth_state == 1u) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_NOT_FOUND;
    }
    if (s_net.conns[conn_id].rx_phys_active) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_BUSY;
    }
#ifndef S5_HOST_TEST
    /* Pre-clean+invalidate RTOS cache lines (DCCIMVAC, never DCIMVAC!) before CPU3 writes Bank-0 DRAM */
    if (cache_va != 0u)
        s5_dcache_clean_inv(cache_va, desc->max_len);
#endif
    s_net.conns[conn_id].rx_phys_active = 1u;
    s_net.conns[conn_id].rx_phys_va     = cache_va;
    s_net.conns[conn_id].rx_phys_len    = desc->max_len;
    s_net.conns[conn_id].rx_phys_token  = desc->token;
    net_dmb();
    int rc = net_tx_push2_locked(shm, S5_NET_MSG_RECV_PHYS, conn_id,
                                 &out, (uint16_t)sizeof(out), 0, 0u, &need_kick);
    if (rc != S5_NET_OK) {
        s_net.conns[conn_id].rx_phys_active = 0u;
        s_net.conns[conn_id].rx_phys_va     = 0u;
        s_net.conns[conn_id].rx_phys_len    = 0u;
        s_net.conns[conn_id].rx_phys_token  = 0u;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return rc;
}

/* ==================== RELIABLE BULK-UDP (BUDP) API ======================= */

int s5_net_budp_open(uint16_t local_port, uint16_t flags, s5_net_budp_cb on_event, void *ctx) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (!on_event) return S5_NET_ERR_INVAL;

    int32_t owner = s5_plugin_find_owner_by_pc((uintptr_t)on_event & ~(uintptr_t)1u);
    if (owner < 0)
        owner = s5_plugin_find_owner_by_pc((uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1u);

    S5NetBudpOpenReq req;
    req.local_port = local_port;
    req.flags      = flags;

    int32_t bid = -1;
    int need_kick = 0;
    int rc = S5_NET_ERR_FULL;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i) {
        if (!s_net.budps[i].used && !s_net.budps[i].open_pending && s_net.budps[i].xfer_mode == 0u) {
            s_net.budps[i].used         = 1u;
            s_net.budps[i].xfer_mode    = 0u;
            s_net.budps[i].open_pending = 1u;
            s_net.budps[i].bound_port   = local_port;
            s_net.budps[i].owner_slot   = (int8_t)owner;
            s_net.budps[i].xfer_va      = 0u;
            s_net.budps[i].xfer_len     = 0u;
            s_net.budps[i].xfer_token   = 0u;
            s_net.budps[i].on_event     = on_event;
            s_net.budps[i].ctx          = ctx;
            bid = (int32_t)i;
            rc = net_tx_push2_locked(shm, S5_NET_MSG_BUDP_OPEN, bid,
                                     &req, (uint16_t)sizeof(req), 0, 0u, &need_kick);
            if (rc != S5_NET_OK)
                net_budp_reset_slot(&s_net.budps[bid]);
            break;
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (bid < 0) return S5_NET_ERR_FULL;
    if (rc != S5_NET_OK) return rc;
    if (need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return (int)bid;
}

static int net_budp_start_xfer(int32_t budp_id, const S5NetBudpXfer *xfer, int is_rx) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (!xfer || xfer->len == 0u || xfer->len > S5_NET_BUDP_MAX_LEN) return S5_NET_ERR_INVAL;
    if (!is_rx && (xfer->peer_ipv4_be == 0u || xfer->peer_port == 0u)) return S5_NET_ERR_INVAL;
    if (is_rx ? ((xfer->phys_addr & 63u) != 0u) : ((xfer->phys_addr & 31u) != 0u))
        return S5_NET_ERR_INVAL;
    if (budp_id < 0 || (uint32_t)budp_id >= S5_NET_MAX_BUDP) return S5_NET_ERR_NOT_FOUND;

    uint32_t raw_addr = xfer->phys_addr;
    if (raw_addr >= 0x70000000u && raw_addr < 0x80000000u) return S5_NET_ERR_INVAL;
    if (raw_addr < 0x70000000u && (raw_addr + xfer->len < raw_addr || raw_addr + xfer->len > 0x70000000u))
        return S5_NET_ERR_INVAL;
    uint32_t bus_pa = (raw_addr < 0x70000000u) ? (raw_addr | 0x80000000u) : raw_addr;
    if (!net_phys_range_allowed(bus_pa, xfer->len, is_rx)) return S5_NET_ERR_INVAL;
    uint32_t cache_va = net_bus_pa_to_cache_va(bus_pa);

    S5NetBudpXfer out = *xfer;
    out.phys_addr = bus_pa;
    int need_kick = 0;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (!s_net.budps[budp_id].used) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_NOT_FOUND;
    }
    if (s_net.budps[budp_id].xfer_mode != 0u) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_BUSY;
    }
#ifndef S5_HOST_TEST
    if (cache_va != 0u) {
        if (is_rx) s5_dcache_clean_inv(cache_va, xfer->len);
        else       s5_dcache_clean(cache_va, xfer->len);
    }
#endif
    s_net.budps[budp_id].xfer_mode  = is_rx ? 2u : 1u;
    s_net.budps[budp_id].xfer_va    = cache_va;
    s_net.budps[budp_id].xfer_len   = xfer->len;
    s_net.budps[budp_id].xfer_token = xfer->token;
    net_dmb();
    int rc = net_tx_push2_locked(shm, is_rx ? S5_NET_MSG_BUDP_RX : S5_NET_MSG_BUDP_TX,
                                 budp_id, &out, (uint16_t)sizeof(out), 0, 0u, &need_kick);
    if (rc != S5_NET_OK) {
        s_net.budps[budp_id].xfer_mode  = 0u;
        s_net.budps[budp_id].xfer_va    = 0u;
        s_net.budps[budp_id].xfer_len   = 0u;
        s_net.budps[budp_id].xfer_token = 0u;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return rc;
}

int s5_net_budp_send_phys(int32_t budp_id, const S5NetBudpXfer *xfer) {
    return net_budp_start_xfer(budp_id, xfer, 0);
}

int s5_net_budp_recv_phys(int32_t budp_id, const S5NetBudpXfer *xfer) {
    return net_budp_start_xfer(budp_id, xfer, 1);
}

int s5_net_budp_close(int32_t budp_id) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (budp_id < 0 || (uint32_t)budp_id >= S5_NET_MAX_BUDP) return S5_NET_ERR_NOT_FOUND;
    int need_kick = 0;
    int rc = S5_NET_ERR_NOT_FOUND;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        rc = S5_NET_ERR_DISABLED;
    } else if (s_net.budps[budp_id].used) {
        s_net.budps[budp_id].used       = 0u;
        s_net.budps[budp_id].bound_port = 0u;
        /* Preserve xfer_* and on_event/ctx while a DMA transfer is in-flight so CPU3's trailing
         * BUDP_TX_DONE/RX_DONE still invalidates Bank-0 D-cache and notifies the DMA owner. */
        if (s_net.budps[budp_id].xfer_mode == 0u) {
            s_net.budps[budp_id].owner_slot = -1;
            s_net.budps[budp_id].xfer_va    = 0u;
            s_net.budps[budp_id].xfer_len   = 0u;
            s_net.budps[budp_id].xfer_token = 0u;
            s_net.budps[budp_id].on_event   = 0;
            s_net.budps[budp_id].ctx        = 0;
        }
        rc = net_tx_push2_locked(shm, S5_NET_MSG_BUDP_CLOSE, budp_id,
                                 0, 0u, 0, 0u, &need_kick);
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc == S5_NET_OK && need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    return rc;
}

uint16_t s5_net_budp_get_port(int32_t budp_id) {
    if (!s_net.enabled || budp_id < 0 || (uint32_t)budp_id >= S5_NET_MAX_BUDP || !s_net.budps[budp_id].used)
        return 0u;
    return s_net.budps[budp_id].bound_port;
}

int s5_net_c3_exec(const char *cmd, s5_net_c3_exec_cb cb, void *ctx, uint32_t *out_seq) {
    volatile uint8_t *shm = net_shm_base();
    if (!s_net.enabled || !shm) return S5_NET_ERR_DISABLED;
    if (!cmd || !cmd[0] || !cb) return S5_NET_ERR_INVAL;
    uint32_t len = 0u;
    while (cmd[len] && len < 1024u) len++;
    if (len == 0u || len >= 1024u) return S5_NET_ERR_INVAL;

    int need_kick = 0;
    uint32_t seq = 0u;
    s5_mutex_lock(&s_net.tx_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (s_net.c3_exec_cb != 0) {
        s5_mutex_unlock(&s_net.tx_lock);
        return S5_NET_ERR_BUSY;
    }
    seq = ++s_net.c3_exec_seq;
    if (seq == 0u) seq = ++s_net.c3_exec_seq;
    s_net.c3_exec_cb  = cb;
    s_net.c3_exec_ctx = ctx;
    int rc = net_tx_push2_locked(shm, S5_NET_MSG_C3_EXEC_REQ, (int32_t)seq,
                                 cmd, (uint16_t)len, 0, 0u, &need_kick);
    if (rc != S5_NET_OK) {
        s_net.c3_exec_cb  = 0;
        s_net.c3_exec_ctx = 0;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (rc != S5_NET_OK) return rc;
    if (need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
    if (out_seq) *out_seq = seq;
    return S5_NET_OK;
}

void s5_net_c3_exec_abort(uint32_t seq) {
    volatile uint8_t *shm = net_shm_base();
    int need_kick = 0;
    s5_mutex_lock(&s_net.tx_lock);
    if (seq == 0u || seq == s_net.c3_exec_seq) {
        s_net.c3_exec_cb  = 0;
        s_net.c3_exec_ctx = 0;
        if (s_net.enabled && shm) {
            (void)net_tx_push2_locked(shm, S5_NET_MSG_C3_EXEC_ABORT, (int32_t)seq,
                                      0, 0u, 0, 0u, &need_kick);
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (need_kick)
        net_icc_kick(S5_NET_ICC_KICK);
}

/* ========================= PLAN A: ZERO-COPY POOL ======================== */

static inline uint8_t *net_zc_tx_ptr(uint32_t slot_id) {
#ifdef S5_HOST_TEST
    return s_host_shm + S5_NET_ZC_TX_POOL_OFF + slot_id * S5_NET_ZC_SLOT_SIZE;
#else
    /* Cached Low-VA Bank-0 alias (0x07A20000+): full L1/L2 WBWA speed for RTOS plugins */
    return (uint8_t *)(uintptr_t)((S5_NET_SHM_PHYS_ADDR - 0x80000000u) +
                                  S5_NET_ZC_TX_POOL_OFF + slot_id * S5_NET_ZC_SLOT_SIZE);
#endif
}

static inline uint8_t *net_zc_rx_ptr(uint32_t slot_id) {
#ifdef S5_HOST_TEST
    return s_host_shm + S5_NET_ZC_RX_POOL_OFF + slot_id * S5_NET_ZC_SLOT_SIZE;
#else
    return (uint8_t *)(uintptr_t)((S5_NET_SHM_PHYS_ADDR - 0x80000000u) +
                                  S5_NET_ZC_RX_POOL_OFF + slot_id * S5_NET_ZC_SLOT_SIZE);
#endif
}

void *s5_net_zc_tx_alloc(int32_t *out_slot) {
    if (out_slot) *out_slot = -1;
    if (!s_net.enabled) return 0;
    volatile uint8_t *shm = net_shm_base();
    if (!shm) return 0;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    s5_mutex_lock(&s_net.tx_lock);
    for (uint32_t n = 0u; n < S5_NET_ZC_TX_SLOTS; ++n) {
        uint32_t s = ((uint32_t)s_net.zc_tx_cursor + n) & (S5_NET_ZC_TX_SLOTS - 1u);
        if (hdr->zc_tx_owner[s] == S5_NET_ZC_FREE) {
            /* Acquire barrier after observing CPU3's FREE release before RTOS writes slot */
            net_dmb();
            hdr->zc_tx_owner[s] = S5_NET_ZC_PRODUCER;
            s_net.zc_tx_cursor = (uint8_t)((s + 1u) & (S5_NET_ZC_TX_SLOTS - 1u));
            s5_mutex_unlock(&s_net.tx_lock);
            if (out_slot) *out_slot = (int32_t)s;
            return (void *)net_zc_tx_ptr(s);
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    return 0;
}

void s5_net_zc_tx_free(int32_t slot_id) {
    if (!s_net.enabled || slot_id < 0 || (uint32_t)slot_id >= S5_NET_ZC_TX_SLOTS) return;
    volatile uint8_t *shm = net_shm_base();
    if (!shm) return;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    s5_mutex_lock(&s_net.tx_lock);
    net_dmb();
    if (hdr->zc_tx_owner[slot_id] == S5_NET_ZC_PRODUCER)
        hdr->zc_tx_owner[slot_id] = S5_NET_ZC_FREE;
    net_dmb();
    s5_mutex_unlock(&s_net.tx_lock);
}

static int net_zc_tx_submit(int32_t slot_id, uint8_t proto, int32_t handle,
                            uint32_t peer_ipv4_be, uint16_t peer_port, uint32_t len) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (slot_id < 0 || (uint32_t)slot_id >= S5_NET_ZC_TX_SLOTS || len > S5_NET_ZC_SLOT_SIZE)
        return S5_NET_ERR_INVAL;
    volatile uint8_t *shm = net_shm_base();
    if (!shm) return S5_NET_ERR_IO;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    if (hdr->zc_tx_owner[slot_id] != S5_NET_ZC_PRODUCER)
        return S5_NET_ERR_INVAL;

#ifndef S5_HOST_TEST
    if (len > 0u)
        s5_dcache_clean((uint32_t)(uintptr_t)net_zc_tx_ptr((uint32_t)slot_id), len);
#endif
    net_dmb();
    hdr->zc_tx_owner[slot_id] = S5_NET_ZC_INFLIGHT;
    net_dmb();

    S5NetZcDesc desc;
    desc.slot_id      = (uint16_t)slot_id;
    desc.len          = (uint16_t)len;
    desc.proto        = proto;
    desc.flags        = 0u;
    desc.peer_port    = peer_port;
    desc.peer_ipv4_be = peer_ipv4_be;
    desc.reserved     = 0u;
    int rc = net_tx_push(S5_NET_MSG_ZC_TX, handle, &desc, (uint16_t)sizeof(desc));
    if (rc != S5_NET_OK) {
        hdr->zc_tx_owner[slot_id] = S5_NET_ZC_PRODUCER;
        net_dmb();
        return rc;
    }
    s5_mutex_lock(&s_net.tx_lock);
    hdr->zc_tx_pkts++;
    s5_mutex_unlock(&s_net.tx_lock);
    return (int)len;
}

int s5_net_zc_tx_send_tcp(int32_t slot_id, int32_t conn_id, uint32_t len) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (conn_id < 0 || (uint32_t)conn_id >= S5_NET_MAX_CONNS ||
        !s_net.conns[conn_id].used || s_net.conns[conn_id].auth_state == 1u)
        return S5_NET_ERR_NOT_FOUND;
    return net_zc_tx_submit(slot_id, S5_NET_ZC_PROTO_TCP, conn_id, 0u, 0u, len);
}

int s5_net_zc_tx_send_udp(int32_t slot_id, int32_t udp_id, uint32_t peer_ipv4_be,
                          uint16_t peer_port, uint32_t len) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (udp_id < 0 || (uint32_t)udp_id >= S5_NET_MAX_UDP || !s_net.udps[udp_id].used)
        return S5_NET_ERR_NOT_FOUND;
    if (peer_port == 0u) return S5_NET_ERR_INVAL;
    return net_zc_tx_submit(slot_id, S5_NET_ZC_PROTO_UDP, udp_id, peer_ipv4_be, peer_port, len);
}

static void net_zc_rx_release_raw(int32_t slot_id) {
    if (!s_net.enabled || slot_id < 0 || (uint32_t)slot_id >= S5_NET_ZC_RX_SLOTS) return;
    volatile uint8_t *shm = net_shm_base();
    if (!shm) return;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    net_dmb();
    if (hdr->zc_rx_owner[slot_id] != S5_NET_ZC_INFLIGHT) return;
#ifndef S5_HOST_TEST
    s5_dcache_clean_inv((uint32_t)(uintptr_t)net_zc_rx_ptr((uint32_t)slot_id), S5_NET_ZC_SLOT_SIZE);
#endif
    net_dmb();
    hdr->zc_rx_owner[slot_id] = S5_NET_ZC_FREE;
    net_dmb();
}

int s5_net_zc_rx_retain(const void *buf) {
    if (!s_net.enabled || !buf) return S5_NET_ERR_INVAL;
    uintptr_t p    = (uintptr_t)buf;
    uintptr_t base = (uintptr_t)net_zc_rx_ptr(0u);
    if (p < base) return S5_NET_ERR_INVAL;
    uintptr_t diff = p - base;
    if (diff >= (uintptr_t)S5_NET_ZC_RX_SLOTS * S5_NET_ZC_SLOT_SIZE) return S5_NET_ERR_INVAL;
    uint32_t sid = (uint32_t)(diff / S5_NET_ZC_SLOT_SIZE);
    if ((int32_t)sid != s_net.zc_rx_cur_slot) return S5_NET_ERR_INVAL;
    volatile uint8_t *shm = net_shm_base();
    if (!shm) return S5_NET_ERR_IO;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    if (hdr->zc_rx_owner[sid] != S5_NET_ZC_INFLIGHT) return S5_NET_ERR_INVAL;
    net_zc_rx_mask_set(sid);
    s_net.zc_rx_cur_retained = 1u;
    return (int)sid;
}

void s5_net_zc_rx_release(int32_t slot_id) {
    if (!s_net.enabled || slot_id < 0 || (uint32_t)slot_id >= S5_NET_ZC_RX_SLOTS) return;
    /* Atomically claim the retained bit so neither a worker-vs-poll race nor a duplicate
     * plugin release can ever invalidate/free a slot already reused by CPU3! */
    if (!net_zc_rx_mask_test_and_clear((uint32_t)slot_id))
        return;
    net_zc_rx_release_raw(slot_id);
}

/* ========================= FIRST-CLASS BLUETOOTH API ===================== */

static void bt_dispatch_event(uint32_t ev_type, const void *data, uint32_t len) {
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
        s5_bt_event_cb cb = 0;
        void *ctx = 0;
        s5_mutex_lock(&s_net.tx_lock);
        if (s_net.bt_listeners[i].used && s_net.bt_listeners[i].on_event) {
            cb  = s_net.bt_listeners[i].on_event;
            ctx = s_net.bt_listeners[i].ctx;
            __atomic_store_n(&s_net.active_cb_pc, (uintptr_t)cb, __ATOMIC_RELEASE);
            net_dmb();
        }
        s5_mutex_unlock(&s_net.tx_lock);
        if (cb) {
            cb(ctx, ev_type, data, len);
            __atomic_store_n(&s_net.active_cb_pc, 0u, __ATOMIC_RELEASE);
        }
    }
}

int s5_bt_set_enabled(int enable, uint32_t flags) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    s5_mutex_lock(&s_net.ctrl_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_DISABLED;
    }
    uint32_t oidx = bt_owner_idx(owner);
    if (enable) {
        if (!bt_lease_allows_owner_locked(owner)) {
            s5_mutex_unlock(&s_net.ctrl_lock);
            return S5_NET_ERR_BUSY;
        }
#ifndef S5_HOST_TEST
        if (!s_net.mt6630_hw_on && *(const volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK != 0u) {
            s5_mutex_unlock(&s_net.ctrl_lock);
            return S5_NET_ERR_BUSY;
        }
#endif
        if (s_net.bt_refcnt > 0u) {
            if ((flags & S5_BT_FLAG_FORCE_WMT) != 0u && !s_net.mt6630_hw_on)
                net_mt6630_hw_power_on();
            if (s_net.bt_refcnt < 255u && s_net.bt_owner_refs[oidx] < 255u) {
                s_net.bt_refcnt++;
                s_net.bt_owner_refs[oidx]++;
            }
            s5_mutex_unlock(&s_net.ctrl_lock);
            return S5_NET_OK;
        }
        if ((flags & S5_BT_FLAG_FORCE_WMT) != 0u)
            net_mt6630_hw_power_on();
        S5BtCtrlReq req;
        req.enable   = 1u;
        req.flags    = (uint8_t)(flags & 0xFFu);
        req.reserved = 0u;
        int rc = net_tx_push(S5_NET_MSG_BT_CTRL, 0, &req, (uint16_t)sizeof(req));
        if (rc == S5_NET_OK) {
            s_net.bt_refcnt           = 1u;
            s_net.bt_owner_refs[oidx] = 1u;
            s_net.bt_status.enabled   = 1u;
        }
        s5_mutex_unlock(&s_net.ctrl_lock);
        return rc;
    } else {
        if (!bt_lease_allows_owner_locked(owner)) {
            s5_mutex_unlock(&s_net.ctrl_lock);
            return S5_NET_ERR_BUSY;
        }
        if (s_net.bt_owner_refs[oidx] == 0u || s_net.bt_refcnt == 0u) {
            s5_mutex_unlock(&s_net.ctrl_lock);
            return S5_NET_OK;
        }
        if (s_net.bt_refcnt > 1u) {
            s_net.bt_owner_refs[oidx]--;
            s_net.bt_refcnt--;
            s5_mutex_unlock(&s_net.ctrl_lock);
            return S5_NET_OK;
        }
        S5BtCtrlReq req;
        req.enable   = 0u;
        req.flags    = (uint8_t)(flags & 0xFFu);
        req.reserved = 0u;
        int rc = net_tx_push(S5_NET_MSG_BT_CTRL, 0, &req, (uint16_t)sizeof(req));
        if (rc == S5_NET_OK) {
            s_net.bt_owner_refs[oidx]   = 0u;
            s_net.bt_refcnt             = 0u;
            s_net.bt_status.enabled     = 0u;
            s_net.bt_status.ready       = 0u;
            s_net.bt_status.scanning    = 0u;
            s_net.bt_status.advertising = 0u;
        }
        s5_mutex_unlock(&s_net.ctrl_lock);
        return rc;
    }
}

int s5_bt_lease_acquire(const char *tag) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    uint32_t oidx = bt_owner_idx(owner);
    s5_mutex_lock(&s_net.ctrl_lock);
    if (s_net.bt_lease_active) {
        if ((int32_t)s_net.bt_lease_owner == owner) {
            s5_mutex_unlock(&s_net.ctrl_lock);
            return S5_NET_OK;
        }
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_BUSY;
    }
    if (s_net.bt_refcnt > s_net.bt_owner_refs[oidx]) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_BUSY;
    }
    s_net.bt_lease_active = 1u;
    s_net.bt_lease_owner  = (int8_t)owner;
    uint32_t i = 0u;
    if (tag) {
        while (tag[i] && i + 1u < S5_BT_LEASE_TAG_MAX) {
            s_net.bt_lease_tag[i] = tag[i];
            i++;
        }
    }
    s_net.bt_lease_tag[i] = '\0';
    s5_mutex_unlock(&s_net.ctrl_lock);
    return S5_NET_OK;
}

int s5_bt_lease_release(void) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    s5_mutex_lock(&s_net.ctrl_lock);
    if (!s_net.bt_lease_active) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_OK;
    }
    if ((int32_t)s_net.bt_lease_owner != owner) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_BUSY;
    }
    s_net.bt_lease_active = 0u;
    s_net.bt_lease_owner  = S5_BT_OWNER_NONE;
    s_net.bt_lease_tag[0] = '\0';
    s5_mutex_unlock(&s_net.ctrl_lock);
    return S5_NET_OK;
}

int s5_bt_lease_get_owner(uint8_t *out_active, char *out_tag, uint32_t tag_cap) {
    s5_mutex_lock(&s_net.ctrl_lock);
    uint8_t active = s_net.bt_lease_active;
    if (out_active) *out_active = active;
    if (out_tag && tag_cap > 0u) {
        uint32_t i = 0u;
        if (active) {
            while (s_net.bt_lease_tag[i] && i + 1u < tag_cap && i + 1u < S5_BT_LEASE_TAG_MAX) {
                out_tag[i] = s_net.bt_lease_tag[i];
                i++;
            }
        }
        out_tag[i] = '\0';
    }
    s5_mutex_unlock(&s_net.ctrl_lock);
    return S5_NET_OK;
}

int s5_bt_get_status(S5BtStatus *out) {
    if (!out) return S5_NET_ERR_INVAL;
    const uint8_t *s = (const uint8_t *)&s_net.bt_status;
    uint8_t *d = (uint8_t *)out;
    for (uint32_t i = 0u; i < sizeof(*out); ++i) d[i] = s[i];
    return S5_NET_OK;
}

static int net_cb_owned_by(const void *cb_ptr, int32_t owner_slot) {
#ifdef S5_HOST_TEST
    (void)cb_ptr; (void)owner_slot;
    return 0;
#else
    if (!cb_ptr || owner_slot < 0) return 0;
    return (s5_plugin_find_owner_by_pc((uintptr_t)cb_ptr & ~(uintptr_t)1u) == owner_slot) ? 1 : 0;
#endif
}

void s5_net_release_owner(int32_t owner_slot) {
    if (owner_slot < 0) return;

    /* Fast-path: return immediately with 0 sleep when owner_slot holds zero net/BT callbacks!
     * Eliminates 500-1000 ms stalls during non-network plugin unload / hotrun teardown. */
    int has_any = 0;
    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS && !has_any; ++i) {
        if (s_net.listeners[i].used &&
            (net_cb_owned_by((const void *)s_net.listeners[i].on_event, owner_slot) ||
             net_cb_owned_by((const void *)s_net.listeners[i].on_accept, owner_slot)))
            has_any = 1;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS && !has_any; ++i) {
        if (net_cb_owned_by((const void *)s_net.conns[i].on_event, owner_slot))
            has_any = 1;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP && !has_any; ++i) {
        if (net_cb_owned_by((const void *)s_net.udps[i].on_event, owner_slot))
            has_any = 1;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP && !has_any; ++i) {
        if ((s_net.budps[i].used || s_net.budps[i].xfer_mode != 0u || s_net.budps[i].on_event != 0) &&
            ((int32_t)s_net.budps[i].owner_slot == owner_slot ||
             net_cb_owned_by((const void *)s_net.budps[i].on_event, owner_slot)))
            has_any = 1;
    }
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS && !has_any; ++i) {
        if (s_net.bt_listeners[i].used &&
            ((int32_t)s_net.bt_listeners[i].owner_slot == owner_slot ||
             net_cb_owned_by((const void *)s_net.bt_listeners[i].on_event, owner_slot)))
            has_any = 1;
    }
    if (!has_any && s_net.bt_owner_refs[bt_owner_idx(owner_slot)] != 0u)
        has_any = 1;
    if (!has_any && s_net.bt_lease_active && (int32_t)s_net.bt_lease_owner == owner_slot)
        has_any = 1;
    if (!has_any && net_cb_owned_by((const void *)s_net.c3_exec_cb, owner_slot))
        has_any = 1;
    /* ARMv7 Load-Load barrier: pair with producer (STR active_cb_pc/detached_firing; DMB; STR slot=0) */
    net_dmb();
    if (!has_any &&
        (__atomic_load_n(&s_net.detached_firing, __ATOMIC_ACQUIRE) != 0u ||
         net_cb_owned_by((const void *)__atomic_load_n(&s_net.active_cb_pc, __ATOMIC_ACQUIRE), owner_slot)))
        has_any = 1;
    if (!has_any) return;

    /* Hold s_net.poll_busy atomically across the detach phase so uiTSK's s5_net_poll()
     * cannot enter mid-detach on udps[], bt_listeners[], or c3_exec_cb (bounded 500 ms). */
    int held_poll_busy = 0;
    for (uint32_t w = 0u; w < 500u; w += 2u) {
        if (__sync_lock_test_and_set(&s_net.poll_busy, 1u) == 0u) {
            held_poll_busy = 1;
            break;
        }
        s5_yield_ms(2u);
    }

    volatile uint8_t *shm = net_shm_base();

    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        int need_kick = 0;
        s5_mutex_lock(&s_net.tx_lock);
        if (s_net.listeners[i].used &&
            (net_cb_owned_by((const void *)s_net.listeners[i].on_event, owner_slot) ||
             net_cb_owned_by((const void *)s_net.listeners[i].on_accept, owner_slot))) {
            s_net.listeners[i].used      = 0u;
            s_net.listeners[i].auth_req  = 0u;
            s_net.listeners[i].on_accept = 0;
            s_net.listeners[i].on_event  = 0;
            s_net.listeners[i].ctx       = 0;
            if (s_net.enabled && shm) {
                (void)net_tx_push2_locked(shm, S5_NET_MSG_LISTEN_CLOSE, (int32_t)i,
                                          0, 0u, 0, 0u, &need_kick);
            }
        }
        s5_mutex_unlock(&s_net.tx_lock);
        if (need_kick)
            net_icc_kick(S5_NET_ICC_KICK);
    }
    uint32_t conn_dma_drain_mask = 0u;
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        int need_kick = 0;
        s5_mutex_lock(&s_net.tx_lock);
        if (net_cb_owned_by((const void *)s_net.conns[i].on_event, owner_slot)) {
            if (s_net.conns[i].used && s_net.enabled && shm) {
                (void)net_tx_push2_locked(shm, S5_NET_MSG_CLOSE_CONN, (int32_t)i,
                                          0, 0u, 0, 0u, &need_kick);
            }
            s_net.conns[i].used       = 0u;
            s_net.conns[i].auth_state = 0u;
            s_net.conns[i].on_event   = 0;
            s_net.conns[i].ctx        = 0;
            if (!s_net.enabled) {
                net_conn_reset_dma_fields(&s_net.conns[i]);
            } else if (s_net.conns[i].rx_phys_active || s_net.conns[i].phys_tx_inflight > 0u) {
                conn_dma_drain_mask |= (1u << i);
            }
        }
        s5_mutex_unlock(&s_net.tx_lock);
        if (need_kick)
            net_icc_kick(S5_NET_ICC_KICK);
    }
    uint32_t udp_dma_drain_mask = 0u;
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
        int need_kick = 0;
        s5_mutex_lock(&s_net.tx_lock);
        if (net_cb_owned_by((const void *)s_net.udps[i].on_event, owner_slot)) {
            if (s_net.udps[i].used && s_net.enabled && shm) {
                (void)net_tx_push2_locked(shm, S5_NET_MSG_UDP_CLOSE, (int32_t)i,
                                          0, 0u, 0, 0u, &need_kick);
            }
            s_net.udps[i].used       = 0u;
            s_net.udps[i].bound_port = 0u;
            s_net.udps[i].on_event   = 0;
            s_net.udps[i].ctx        = 0;
            if (!s_net.enabled) {
                s_net.udps[i].phys_tx_inflight = 0u;
            } else if (s_net.udps[i].phys_tx_inflight > 0u) {
                udp_dma_drain_mask |= (1u << i);
            }
        }
        s5_mutex_unlock(&s_net.tx_lock);
        if (need_kick)
            net_icc_kick(S5_NET_ICC_KICK);
    }
    uint32_t budp_dma_drain_mask = 0u;
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i) {
        int need_kick = 0;
        s5_mutex_lock(&s_net.tx_lock);
        if ((s_net.budps[i].used || s_net.budps[i].xfer_mode != 0u || s_net.budps[i].on_event != 0) &&
            ((int32_t)s_net.budps[i].owner_slot == owner_slot ||
             net_cb_owned_by((const void *)s_net.budps[i].on_event, owner_slot))) {
            if (s_net.budps[i].used && s_net.enabled && shm) {
                (void)net_tx_push2_locked(shm, S5_NET_MSG_BUDP_CLOSE, (int32_t)i,
                                          0, 0u, 0, 0u, &need_kick);
            }
            if (!s_net.enabled) {
                net_budp_reset_slot(&s_net.budps[i]);
            } else {
                /* Detach unloading plugin callbacks atomically under tx_lock; keep xfer_mode active until CPU3 ACKs close */
                s_net.budps[i].used       = 0u;
                s_net.budps[i].bound_port = 0u;
                s_net.budps[i].owner_slot = -1;
                s_net.budps[i].on_event   = 0;
                s_net.budps[i].ctx        = 0;
                if (s_net.budps[i].xfer_mode == 0u) {
                    s_net.budps[i].xfer_va    = 0u;
                    s_net.budps[i].xfer_len   = 0u;
                    s_net.budps[i].xfer_token = 0u;
                } else {
                    budp_dma_drain_mask |= (1u << i);
                }
            }
        }
        s5_mutex_unlock(&s_net.tx_lock);
        if (need_kick)
            net_icc_kick(S5_NET_ICC_KICK);
    }
    /* Detach BT & c3_exec callbacks atomically under tx_lock BEFORE releasing poll_busy */
    {
        int need_kick = 0;
        s5_mutex_lock(&s_net.tx_lock);
        for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
            if (s_net.bt_listeners[i].used &&
                ((int32_t)s_net.bt_listeners[i].owner_slot == owner_slot ||
                 net_cb_owned_by((const void *)s_net.bt_listeners[i].on_event, owner_slot))) {
                s_net.bt_listeners[i].used       = 0u;
                s_net.bt_listeners[i].owner_slot = -1;
                s_net.bt_listeners[i].on_event   = 0;
                s_net.bt_listeners[i].ctx        = 0;
            }
        }
        if (net_cb_owned_by((const void *)s_net.c3_exec_cb, owner_slot)) {
            s_net.c3_exec_cb  = 0;
            s_net.c3_exec_ctx = 0;
            if (s_net.enabled && shm) {
                (void)net_tx_push2_locked(shm, S5_NET_MSG_C3_EXEC_ABORT, 0,
                                          0, 0u, 0, 0u, &need_kick);
            }
        }
        s5_mutex_unlock(&s_net.tx_lock);
        if (need_kick)
            net_icc_kick(S5_NET_ICC_KICK);
    }
    net_dmb();
    if (held_poll_busy)
        __sync_lock_release(&s_net.poll_busy);

    /* Clean up any leaked BT refcount / exclusive lease owned by owner_slot.
     * Runs strictly AFTER releasing poll_busy to preserve ctrl_lock -> poll_busy hierarchy. */
    {
        uint32_t oidx = bt_owner_idx(owner_slot);
        s5_mutex_lock(&s_net.ctrl_lock);
        uint8_t is_lease_owner = (s_net.bt_lease_active && (int32_t)s_net.bt_lease_owner == owner_slot) ? 1u : 0u;
        uint8_t owned_refs = s_net.bt_owner_refs[oidx];
        if (is_lease_owner && s_net.enabled) {
            S5BtAdvRawCfg acfg;
            uint8_t *ap = (uint8_t *)&acfg;
            for (uint32_t i = 0u; i < sizeof(acfg); ++i) ap[i] = 0u;
            (void)net_tx_push(S5_NET_MSG_BT_ADV_RAW, 0, &acfg, (uint16_t)sizeof(acfg));
        }
        if (owned_refs > 0u) {
            s_net.bt_owner_refs[oidx] = 0u;
            if (owned_refs >= s_net.bt_refcnt) {
                if (s_net.enabled) {
                    S5BtCtrlReq req;
                    req.enable   = 0u;
                    req.flags    = 0u;
                    req.reserved = 0u;
                    (void)net_tx_push(S5_NET_MSG_BT_CTRL, 0, &req, (uint16_t)sizeof(req));
                }
                s_net.bt_refcnt             = 0u;
                s_net.bt_status.enabled     = 0u;
                s_net.bt_status.ready       = 0u;
                s_net.bt_status.scanning    = 0u;
                s_net.bt_status.advertising = 0u;
            } else {
                s_net.bt_refcnt = (uint8_t)(s_net.bt_refcnt - owned_refs);
            }
        }
        if (is_lease_owner) {
            s_net.bt_lease_active = 0u;
            s_net.bt_lease_owner  = S5_BT_OWNER_NONE;
            s_net.bt_lease_tag[0] = '\0';
        }
        s5_mutex_unlock(&s_net.ctrl_lock);
    }

    if ((conn_dma_drain_mask != 0u || udp_dma_drain_mask != 0u || budp_dma_drain_mask != 0u) && s_net.enabled) {
        /* Bounded drain so CPU3 finishes/aborts any active TCP/UDP/BUDP TX+RX DMA before s5_heap_free_owner() */
        for (uint32_t w = 0u; w < 500u; w += 2u) {
            uint32_t still = 0u;
            s5_mutex_lock(&s_net.tx_lock);
            for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
                if ((conn_dma_drain_mask & (1u << i)) &&
                    (s_net.conns[i].rx_phys_active || s_net.conns[i].phys_tx_inflight > 0u))
                    still = 1u;
            }
            for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
                if ((udp_dma_drain_mask & (1u << i)) && s_net.udps[i].phys_tx_inflight > 0u)
                    still = 1u;
            }
            for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i) {
                if ((budp_dma_drain_mask & (1u << i)) && s_net.budps[i].xfer_mode != 0u)
                    still = 1u;
            }
            s5_mutex_unlock(&s_net.tx_lock);
            if (!still) break;
            if (!s_net.poll_busy) (void)s5_net_poll();
            s5_yield_ms(2u);
        }
    }
    net_dmb();
    for (uint32_t w = 0u; s_net.poll_busy && w < 500u; w += 2u)
        s5_yield_ms(2u);
}

int s5_bt_register_cb(s5_bt_event_cb on_event, void *ctx) {
    if (!on_event) return S5_NET_ERR_INVAL;
    int32_t owner = s5_plugin_find_owner_by_pc((uintptr_t)on_event & ~(uintptr_t)1u);
    if (owner < 0)
        owner = s5_plugin_find_owner_by_pc((uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1u);
    int res = S5_NET_ERR_FULL;
    s5_mutex_lock(&s_net.tx_lock);
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
        if (!s_net.bt_listeners[i].used) {
            s_net.bt_listeners[i].used       = 1u;
            s_net.bt_listeners[i].owner_slot = (int8_t)owner;
            s_net.bt_listeners[i].on_event   = on_event;
            s_net.bt_listeners[i].ctx        = ctx;
            res = (int)i;
            break;
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    return res;
}

int s5_bt_unregister_cb(int32_t handle) {
    if (handle < 0 || (uint32_t)handle >= S5_BT_MAX_LISTENERS)
        return S5_NET_ERR_NOT_FOUND;
    int rc = S5_NET_ERR_NOT_FOUND;
    s5_mutex_lock(&s_net.tx_lock);
    if (s_net.bt_listeners[handle].used) {
        s_net.bt_listeners[handle].used       = 0u;
        s_net.bt_listeners[handle].owner_slot = -1;
        s_net.bt_listeners[handle].on_event   = 0;
        s_net.bt_listeners[handle].ctx        = 0;
        rc = S5_NET_OK;
    }
    s5_mutex_unlock(&s_net.tx_lock);
    return rc;
}

static int bt_adv_raw_for_owner(int32_t owner, uint8_t connectable, uint16_t interval_ms,
                                const uint8_t *adv_data, uint8_t adv_len,
                                const uint8_t *scan_rsp, uint8_t scan_rsp_len) {
    if (adv_len > 31u || scan_rsp_len > 31u) return S5_NET_ERR_INVAL;
    if ((adv_len > 0u && !adv_data) || (scan_rsp_len > 0u && !scan_rsp)) return S5_NET_ERR_INVAL;
    s5_mutex_lock(&s_net.ctrl_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (!bt_lease_allows_owner_locked(owner)) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_BUSY;
    }
    S5BtAdvRawCfg cfg;
    uint8_t *p = (uint8_t *)&cfg;
    for (uint32_t i = 0u; i < sizeof(cfg); ++i) p[i] = 0u;
    cfg.enable       = 1u;
    cfg.connectable  = connectable ? 1u : 0u;
    cfg.interval_ms  = interval_ms ? interval_ms : 150u;
    cfg.adv_len      = adv_len;
    cfg.scan_rsp_len = scan_rsp_len;
    for (uint8_t i = 0u; i < adv_len; ++i)      cfg.adv_data[i]      = adv_data[i];
    for (uint8_t i = 0u; i < scan_rsp_len; ++i) cfg.scan_rsp_data[i] = scan_rsp[i];
    int rc = net_tx_push(S5_NET_MSG_BT_ADV_RAW, 0, &cfg, (uint16_t)sizeof(cfg));
    s5_mutex_unlock(&s_net.ctrl_lock);
    return rc;
}

int s5_bt_hci_send(const uint8_t *h4_pkt, uint32_t len) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    if (!h4_pkt || len == 0u || len > S5_BT_MAX_HCI_PKT) return S5_NET_ERR_INVAL;
    s5_mutex_lock(&s_net.ctrl_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (!bt_lease_allows_owner_locked(owner)) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_BUSY;
    }
    int rc = net_tx_push(S5_NET_MSG_BT_HCI_TX, 0, h4_pkt, (uint16_t)len);
    s5_mutex_unlock(&s_net.ctrl_lock);
    return rc;
}

int s5_bt_scan_start(uint8_t active, uint16_t interval_ms, uint16_t window_ms, uint8_t mode) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    s5_mutex_lock(&s_net.ctrl_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (!bt_lease_allows_owner_locked(owner)) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_BUSY;
    }
    S5BtScanCfg cfg;
    cfg.enable      = 1u;
    cfg.active      = active ? 1u : 0u;
    cfg.mode        = mode;
    cfg.filter_dup  = 0u;
    cfg.interval_ms = interval_ms ? interval_ms : 60u;
    cfg.window_ms   = window_ms ? window_ms : 30u;
    int rc = net_tx_push(S5_NET_MSG_BT_SCAN_CFG, 0, &cfg, (uint16_t)sizeof(cfg));
    s5_mutex_unlock(&s_net.ctrl_lock);
    return rc;
}

int s5_bt_scan_stop(void) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    s5_mutex_lock(&s_net.ctrl_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (!bt_lease_allows_owner_locked(owner)) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_BUSY;
    }
    S5BtScanCfg cfg;
    uint8_t *p = (uint8_t *)&cfg;
    for (uint32_t i = 0u; i < sizeof(cfg); ++i) p[i] = 0u;
    int rc = net_tx_push(S5_NET_MSG_BT_SCAN_CFG, 0, &cfg, (uint16_t)sizeof(cfg));
    s5_mutex_unlock(&s_net.ctrl_lock);
    return rc;
}

int s5_bt_adv_start(const char *name, const uint8_t *mfg_data, uint8_t mfg_len, uint16_t interval_ms) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    /* Build standard 31-byte BLE AD payload (Flags + Complete Local Name + Mfg Data)
     * and reuse the unified S5_NET_MSG_BT_ADV_RAW wire path. */
    uint8_t ad[31];
    uint8_t pos = 0u;
    ad[pos++] = 0x02u; ad[pos++] = 0x01u; ad[pos++] = 0x06u; /* LE General Disc + No BR/EDR */
    if (name) {
        uint8_t nlen = 0u;
        while (name[nlen] && nlen < S5_BT_ADV_NAME_MAX) nlen++;
        if (nlen > 0u && pos + 2u < 31u) {
            uint8_t room = (uint8_t)(31u - pos - 2u);
            if (nlen > room) nlen = room;
            ad[pos++] = (uint8_t)(nlen + 1u);
            ad[pos++] = 0x09u; /* Complete Local Name */
            for (uint8_t i = 0u; i < nlen; ++i) ad[pos++] = (uint8_t)name[i];
        }
    }
    if (mfg_data && mfg_len > 0u && pos + 2u < 31u) {
        if (mfg_len > S5_BT_ADV_MFG_MAX) mfg_len = S5_BT_ADV_MFG_MAX;
        uint8_t room = (uint8_t)(31u - pos - 2u);
        if (mfg_len > room) mfg_len = room;
        ad[pos++] = (uint8_t)(mfg_len + 1u);
        ad[pos++] = 0xFFu; /* Manufacturer Specific Data */
        for (uint8_t i = 0u; i < mfg_len; ++i) ad[pos++] = mfg_data[i];
    }
    return bt_adv_raw_for_owner(owner, 0u, interval_ms ? interval_ms : 200u, ad, pos, 0, 0u);
}

int s5_bt_adv_raw(uint8_t connectable, uint16_t interval_ms,
                  const uint8_t *adv_data, uint8_t adv_len,
                  const uint8_t *scan_rsp, uint8_t scan_rsp_len) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    return bt_adv_raw_for_owner(owner, connectable, interval_ms, adv_data, adv_len, scan_rsp, scan_rsp_len);
}

int s5_bt_adv_stop(void) {
    int32_t owner = bt_resolve_caller_owner((uintptr_t)__builtin_return_address(0));
    s5_mutex_lock(&s_net.ctrl_lock);
    if (!s_net.enabled) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_DISABLED;
    }
    if (!bt_lease_allows_owner_locked(owner)) {
        s5_mutex_unlock(&s_net.ctrl_lock);
        return S5_NET_ERR_BUSY;
    }
    S5BtAdvRawCfg cfg;
    uint8_t *p = (uint8_t *)&cfg;
    for (uint32_t i = 0u; i < sizeof(cfg); ++i) p[i] = 0u;
    int rc = net_tx_push(S5_NET_MSG_BT_ADV_RAW, 0, &cfg, (uint16_t)sizeof(cfg));
    s5_mutex_unlock(&s_net.ctrl_lock);
    return rc;
}

typedef struct {
    s5_net_event_cb  list_cb[S5_NET_MAX_LISTENERS];
    void            *list_ctx[S5_NET_MAX_LISTENERS];
    s5_net_event_cb  conn_cb[S5_NET_MAX_CONNS];
    void            *conn_ctx[S5_NET_MAX_CONNS];
    s5_net_budp_cb   budp_cb[S5_NET_MAX_BUDP];
    void            *budp_ctx[S5_NET_MAX_BUDP];
    s5_bt_event_cb   bt_cb[S5_BT_MAX_LISTENERS];
    void            *bt_ctx[S5_BT_MAX_LISTENERS];
    s5_net_c3_exec_cb c3_cb;
    void            *c3_ctx;
    uint32_t         c3_seq;
    S5BtStatus       bt_status;
} S5NetDetachedCbs;

/* Serialized by s_net.poll_busy == 1 (0 B stack impact in s5_net_poll) */
static S5NetDetachedCbs s_net_detached;

/* MUST be called while holding s_net.ctrl_lock so a concurrent s5_net_set_enabled(1)
 * can never race and have its newly opened sockets wiped by the crash cleanup path. */
static void net_detach_slots_locked(S5NetDetachedCbs *out, int8_t bt_err, int clear_bt_listeners) {
    /* Mark detached_firing BEFORE clearing slots so s5_net_release_owner() cannot fast-return
     * while net_fire_detached_cbs() is still invoking callbacks into an unloading plugin. */
    __atomic_store_n(&s_net.detached_firing, 1u, __ATOMIC_RELEASE);
    net_dmb();
    uint8_t *op = (uint8_t *)out;
    for (uint32_t i = 0u; i < sizeof(*out); ++i) op[i] = 0u;

    uint8_t *bp = (uint8_t *)&s_net.bt_status;
    for (uint32_t i = 0u; i < sizeof(s_net.bt_status); ++i) bp[i] = 0u;
    s_net.bt_status.last_err = bt_err;
    out->bt_status = s_net.bt_status;

    s5_mutex_lock(&s_net.tx_lock);
    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        if (s_net.listeners[i].used) {
            out->list_cb[i]  = s_net.listeners[i].on_event;
            out->list_ctx[i] = s_net.listeners[i].ctx;
            s_net.listeners[i].used      = 0u;
            s_net.listeners[i].auth_req  = 0u;
            s_net.listeners[i].on_accept = 0;
            s_net.listeners[i].on_event  = 0;
            s_net.listeners[i].ctx       = 0;
        }
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        if (s_net.conns[i].used && s_net.conns[i].auth_state != 1u) {
            out->conn_cb[i]  = s_net.conns[i].on_event;
            out->conn_ctx[i] = s_net.conns[i].ctx;
        }
        s_net.conns[i].used       = 0u;
        s_net.conns[i].auth_state = 0u;
        s_net.conns[i].on_event   = 0;
        s_net.conns[i].ctx        = 0;
        net_conn_reset_dma_fields(&s_net.conns[i]);
    }
    S5NetAuthSlot *as_free = s_net.auth_slots;
    s_net.auth_slots = 0;
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i) {
        if (s_net.budps[i].used) {
            out->budp_cb[i]  = s_net.budps[i].on_event;
            out->budp_ctx[i] = s_net.budps[i].ctx;
        }
        net_budp_reset_slot(&s_net.budps[i]);
    }
    if (s_net.c3_exec_cb) {
        out->c3_cb  = s_net.c3_exec_cb;
        out->c3_ctx = s_net.c3_exec_ctx;
        out->c3_seq = s_net.c3_exec_seq;
        s_net.c3_exec_cb  = 0;
        s_net.c3_exec_ctx = 0;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
        s_net.udps[i].used             = 0u;
        s_net.udps[i].phys_tx_inflight = 0u;
        s_net.udps[i].bound_port       = 0u;
        s_net.udps[i].on_event         = 0;
        s_net.udps[i].ctx              = 0;
    }
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
        if (s_net.bt_listeners[i].used && s_net.bt_listeners[i].on_event) {
            out->bt_cb[i]  = s_net.bt_listeners[i].on_event;
            out->bt_ctx[i] = s_net.bt_listeners[i].ctx;
        }
        if (clear_bt_listeners) {
            s_net.bt_listeners[i].used       = 0u;
            s_net.bt_listeners[i].owner_slot = -1;
            s_net.bt_listeners[i].on_event   = 0;
            s_net.bt_listeners[i].ctx        = 0;
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    if (as_free) s5_heap_free(as_free);
}

static void net_fire_detached_cbs(const S5NetDetachedCbs *det) {
    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        if (det->list_cb[i])
            det->list_cb[i](det->list_ctx[i], (int32_t)i, S5_NET_EV_CLOSED, 0, 0u);
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        if (det->conn_cb[i])
            det->conn_cb[i](det->conn_ctx[i], (int32_t)i, S5_NET_EV_CLOSED, 0, 0u);
    }
    if (det->c3_cb)
        det->c3_cb(det->c3_ctx, det->c3_seq, 1, S5_NET_ERR_IO, 0, 0u);
    for (uint32_t i = 0u; i < S5_NET_MAX_BUDP; ++i) {
        if (det->budp_cb[i])
            det->budp_cb[i](det->budp_ctx[i], (int32_t)i, S5_NET_EV_BUDP_CLOSED, 0);
    }
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
        if (det->bt_cb[i])
            det->bt_cb[i](det->bt_ctx[i], S5_BT_EV_STATUS, &det->bt_status, (uint32_t)sizeof(det->bt_status));
    }
    __atomic_store_n(&s_net.detached_firing, 0u, __ATOMIC_RELEASE);
}

static void net_ingest_debug_log(const uint8_t *data, uint16_t len, int do_flush) {
    if (!data || len == 0u || !S5_LOG_ENABLED()) return;
    uint32_t off = 0u;
    while (off < (uint32_t)len) {
        char chunk[241];
        uint32_t n = (uint32_t)len - off;
        if (n > 240u) n = 240u;
        for (uint32_t k = 0u; k < n; ++k) {
            uint8_t c = data[off + k];
            chunk[k] = (c == 0u) ? ' ' : (char)c;
        }
        chunk[n] = '\0';
        s5_log_str(chunk);
        off += n;
    }
    if (do_flush)
        S5_LOG_FLUSH();
}

#define NET_ABORT_F_MARK_NO_DAEMON (1u << 0)
#define NET_ABORT_F_CLEAR_MARKER   (1u << 1)
#define NET_ABORT_F_CLEAR_LIN_RDY  (1u << 2)
#define NET_ABORT_F_CANCEL_C3      (1u << 3)
#define NET_ABORT_F_COND_PWR_OFF   (1u << 4)

static inline void net_cb_publish_locked(const void *cb) {
    if (cb) {
        __atomic_store_n(&s_net.active_cb_pc, (uintptr_t)cb, __ATOMIC_RELEASE);
        net_dmb();
    }
}

static inline void net_cb_clear(void) {
    __atomic_store_n(&s_net.active_cb_pc, 0u, __ATOMIC_RELEASE);
}

static void net_copy_from_rx(void *dst, const uint8_t *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) d[i] = src[i];
}

static s5_net_event_cb net_take_conn_cb(int32_t cid, int close_slot, void **out_ctx) {
    s5_net_event_cb cb = 0;
    void *ctx = 0;
    s5_mutex_lock(&s_net.tx_lock);
    if (s_net.conns[cid].used && s_net.conns[cid].auth_state != 1u) {
        cb  = s_net.conns[cid].on_event;
        ctx = s_net.conns[cid].ctx;
        net_cb_publish_locked((const void *)cb);
        if (close_slot) {
            s_net.conns[cid].used       = 0u;
            s_net.conns[cid].auth_state = 0u;
        }
    }
    s5_mutex_unlock(&s_net.tx_lock);
    *out_ctx = ctx;
    return cb;
}

static s5_net_udp_cb net_take_udp_cb(int32_t uid, void **out_ctx) {
    s5_net_udp_cb cb = 0;
    void *ctx = 0;
    s5_mutex_lock(&s_net.tx_lock);
    if (s_net.udps[uid].used && s_net.udps[uid].on_event) {
        cb  = s_net.udps[uid].on_event;
        ctx = s_net.udps[uid].ctx;
        net_cb_publish_locked((const void *)cb);
    }
    s5_mutex_unlock(&s_net.tx_lock);
    *out_ctx = ctx;
    return cb;
}

/* MUST be called while holding s_net.ctrl_lock (and s_net.poll_busy == 1). */
static void net_abort_session_locked(volatile uint8_t *shm, S5NetShmHdr *hdr,
                                     int8_t bt_err, uint32_t flags) {
    int was_launched = (s_net.cpu3_launched != 0u) ? 1 : 0;
    if (flags & NET_ABORT_F_MARK_NO_DAEMON) s_net.no_daemon = 1u;
    if (flags & NET_ABORT_F_CLEAR_LIN_RDY) {
        hdr->linux_ready = 0u;
        hdr->wifi_up     = 0u;
    }
    hdr->rtos_enabled = 0u;
    net_clear_sae_hdr(hdr);
    if (flags & NET_ABORT_F_CLEAR_MARKER) {
        *(volatile uint32_t *)(volatile void *)(shm + S5_NET_BOOT_MARKER_OFF) = 0u;
        net_dmb();
    }
    s_net.enabled           = 0u;
    s_net.enable_refcnt     = 0u;
    s_net.bt_refcnt         = 0u;
    bt_reset_lease_and_refs();
    s_net.cpu3_launched     = 0u;
    s_net.cpu3_seen_running = 0u;
    s_net.pure_shm_compat   = 0u;
    s_net.last_linux_ready  = 0u;
    net_zc_rx_mask_clear_all();
    if (flags & NET_ABORT_F_CANCEL_C3)
        s5_cpu3_cancel_launch();
    net_free_staged_assets();
    net_dmb();
    if (!(flags & NET_ABORT_F_COND_PWR_OFF) ||
        (hdr->linux_ready == 0u && (!was_launched || s5_cpu3_get_status() != S5_C3_ST_RUNNING))) {
        net_mt6630_hw_power_off();
    }
    net_detach_slots_locked(&s_net_detached, bt_err, 1);
}

int s5_net_poll(void) {
    /* Strict zero-overhead early exit when disabled */
    if (!s_net.enabled) return 0;
    if (__sync_lock_test_and_set(&s_net.poll_busy, 1u) != 0u) return 0;

    volatile uint8_t *shm = net_shm_base();
    if (!shm) {
        __sync_lock_release(&s_net.poll_busy);
        return 0;
    }
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;

    /* Mirror RTOS Debug Log toggle into SHM only on change (1B compare, 0 overhead) */
    uint8_t want_dbg = S5_LOG_ENABLED() ? 1u : 0u;
    if (hdr->debug_log != want_dbg) {
        hdr->debug_log = want_dbg;
        net_dmb();
    }

    /* Cold-boot handoff & bounded retry / crash recovery:
     *   - Before "C3LD" appears: NEVER send premature 0xC003 ICC_ENABLE kicks.
     *   - Once "C3LD" appears: stage s5_sae.ko & launch s5netd once (fail closed on error, 0 SD thrash).
     *   - Once launched: cap retries, wait >= 3000 ms grace window (unless s5ldr status < 0).
     *   - While linux_ready == 1: detect mid-session s5netd crash/exit via s5ldr status! */
    if (hdr->linux_ready == 0u) {
        s_net.last_linux_ready = 0u;
        if (!s_net.cpu3_launched && !s_net.pure_shm_compat) {
            if (s5_cpu3_is_loader_present()) {
                if (s5_mutex_trylock_bounded(&s_net.ctrl_lock, 0)) {
                    if (!s_net.enabled || s_net.cpu3_launched) {
                        int still_enabled = (s_net.enabled != 0u) ? 1 : 0;
                        s5_mutex_unlock(&s_net.ctrl_lock);
                        if (!still_enabled) {
                            __sync_lock_release(&s_net.poll_busy);
                            return 0;
                        }
                    } else {
                        int launch_failed = 0;
                        uint32_t sae_phys = 0u, sae_size = 0u, sae_crc = 0u;
                        void *sae_buf = 0;
                        net_clear_sae_hdr(hdr);
                        net_free_sae_buf();
                        if (s5_cpu3_read_entry_dram("s5_sae.ko", S5_BD_TYPE_C3_ASSET,
                                                    &sae_phys, &sae_size, &sae_crc, &sae_buf) == S5_CPU3_OK) {
                            s_net.sae_stage_buf  = sae_buf;
                            hdr->asset_sae_phys  = sae_phys;
                            hdr->asset_sae_size  = sae_size;
                            hdr->asset_sae_crc32 = sae_crc;
                            net_dmb();
                        }
                        int lrc = s5_cpu3_launch_stage2("s5netd");
                        if (lrc == S5_CPU3_OK) {
                            s_net.cpu3_launched      = 1u;
                            s_net.cpu3_seen_running  = (s5_cpu3_get_status() == S5_C3_ST_RUNNING) ? 1u : 0u;
                            s_net.enable_retry_ticks = 0u;
                            s_net.enable_retry_count = 0u;
                            s_net.launch_tick_ms     = s5_sys_tick_ms();
                            net_icc_kick(S5_NET_ICC_ENABLE);
                        } else {
                            net_abort_session_locked(shm, hdr, S5_BT_ERR_NO_DAEMON, 0u);
                            launch_failed = 1;
                        }
                        s5_mutex_unlock(&s_net.ctrl_lock);
                        if (launch_failed) {
                            net_log_launch_err("[net] cold-boot s5netd hotload failed lrc=", lrc);
                            net_fire_detached_cbs(&s_net_detached);
                            __sync_lock_release(&s_net.poll_busy);
                            return 0;
                        }
                    }
                }
            } else {
                /* Still waiting for "C3LD": do NOT kick 0xC003 or bump enable_retry_count */
#ifndef S5_HOST_TEST
                uint32_t t_now = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
                if (t_now >= 10000u && s5_mutex_trylock_bounded(&s_net.ctrl_lock, 0)) {
                    int did_cleanup = 0;
                    if (s_net.enabled) {
                        net_abort_session_locked(shm, hdr, S5_BT_ERR_NO_DAEMON, NET_ABORT_F_MARK_NO_DAEMON);
                        did_cleanup = 1;
                    }
                    s5_mutex_unlock(&s_net.ctrl_lock);
                    if (did_cleanup) {
                        S5_LOG("[net] auto-disabled: CPU3 s5ldr absent (requires DEVKIT_NET)\n");
                        net_fire_detached_cbs(&s_net_detached);
                        s5_ui_toast("CORE.net.need_base", 2600u);
                    }
                    __sync_lock_release(&s_net.poll_busy);
                    return 0;
                }
#endif
            }
        } else {
            if (s_net.cpu3_launched && s5_cpu3_is_loader_present()) {
                int32_t c3st = s5_cpu3_get_status();
                s5_cpu3_note_status(c3st);
                if (c3st == S5_C3_ST_RUNNING) {
                    s_net.cpu3_seen_running = 1u;
                } else if (c3st < 0 && s5_mutex_trylock_bounded(&s_net.ctrl_lock, 0)) {
                    /* Stage-2 explicitly rejected/crashed during startup -> clean up immediately */
                    int did_cleanup = 0;
                    if (s_net.enabled) {
                        net_abort_session_locked(shm, hdr, S5_BT_ERR_NO_DAEMON, NET_ABORT_F_CLEAR_MARKER);
                        did_cleanup = 1;
                    }
                    s5_mutex_unlock(&s_net.ctrl_lock);
                    if (did_cleanup) {
                        S5_LOG("[net] CPU3 s5netd crashed during startup; cleaned up\n");
                        net_fire_detached_cbs(&s_net_detached);
                    }
                    __sync_lock_release(&s_net.poll_busy);
                    return 0;
                }
            }
            if (++s_net.enable_retry_ticks >= S5_NET_ENABLE_RETRY_TICKS) {
                s_net.enable_retry_ticks = 0u;
                if (s_net.enable_retry_count < S5_NET_ENABLE_RETRY_MAX) {
                    s_net.enable_retry_count++;
                    net_icc_kick(S5_NET_ICC_ENABLE);
                } else {
                    int should_trip = 1;
#ifndef S5_HOST_TEST
                    uint32_t t_now = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
                    if (s_net.cpu3_launched) {
                        if (t_now == 0u || (t_now - s_net.launch_tick_ms) < 3000u)
                            should_trip = 0;
                    } else {
                        /* Require real live clock >= 10s so slow NET cold-boot & -M none QEMU never false-trip */
                        if (t_now < 10000u) should_trip = 0;
                    }
#endif
                    if (should_trip && s5_mutex_trylock_bounded(&s_net.ctrl_lock, 0)) {
                        int did_cleanup = 0;
                        int show_toast  = 0;
                        if (s_net.enabled) {
                            uint32_t af = NET_ABORT_F_COND_PWR_OFF |
                                (s_net.cpu3_launched
                                 ? (NET_ABORT_F_CLEAR_MARKER | NET_ABORT_F_CANCEL_C3)
                                 : NET_ABORT_F_MARK_NO_DAEMON);
                            net_abort_session_locked(shm, hdr, S5_BT_ERR_NO_DAEMON, af);
                            show_toast  = (s_net.no_daemon != 0u);
                            did_cleanup = 1;
                        }
                        s5_mutex_unlock(&s_net.ctrl_lock);
                        if (did_cleanup) {
                            S5_LOG("[net] auto-disabled: CPU3 s5netd absent (requires DEVKIT_NET)\n");
                            net_fire_detached_cbs(&s_net_detached);
                            if (show_toast)
                                s5_ui_toast("CORE.net.need_base", 2600u);
                        }
                        __sync_lock_release(&s_net.poll_busy);
                        return 0;
                    }
                }
            }
        }
    } else {
        s_net.no_daemon = 0u;
        s_net.enable_retry_ticks = 0u;
        s_net.enable_retry_count = 0u;
        if (s_net.cpu3_launched && s5_cpu3_is_loader_present()) {
            int32_t c3st = s5_cpu3_get_status();
            s5_cpu3_note_status(c3st);
            if (c3st == S5_C3_ST_RUNNING)
                s_net.cpu3_seen_running = 1u;
            if ((c3st < 0 || (s_net.cpu3_seen_running && c3st == S5_C3_ST_IDLE)) &&
                s5_mutex_trylock_bounded(&s_net.ctrl_lock, 0)) {
                /* s5netd crashed or exited unexpectedly mid-session: recover cleanly */
                int did_cleanup = 0;
                if (s_net.enabled) {
                    net_abort_session_locked(shm, hdr, 0, NET_ABORT_F_CLEAR_LIN_RDY | NET_ABORT_F_CLEAR_MARKER);
                    did_cleanup = 1;
                }
                s5_mutex_unlock(&s_net.ctrl_lock);
                if (did_cleanup) {
                    S5_LOG("[net] CPU3 s5netd exited unexpectedly; cleaned up\n");
                    net_fire_detached_cbs(&s_net_detached);
                }
                __sync_lock_release(&s_net.poll_busy);
                return 0;
            }
        }
        if (s_net.sae_stage_buf || s5_cpu3_has_stage2_buf()) {
            net_clear_sae_hdr(hdr);
            net_free_staged_assets();
        }
        if (s_net.last_linux_ready == 0u) {
            s_net.last_linux_ready = 1u;
            if (s_net.cpu3_launched) {
                s5_cpu3_mark_healthy();
                net_clear_sae_hdr(hdr);
                net_free_staged_assets();
            }
            net_dmb();
            /* Kick once if setup frames (listen/BT/AP) were queued while linux_ready was 0 */
            if (hdr->tx_head != hdr->tx_tail)
                net_icc_kick(S5_NET_ICC_KICK);
        }
    }

    uint8_t *rx_tmp = (uint8_t *)(void *)(shm + S5_NET_RTOS_SCRATCH_OFF);

    int processed = 0;
    S5NetFrameHdr fh;
    while (processed < 128 && s_net.enabled && net_rx_pop(&fh, rx_tmp)) {
        processed++;
        if (fh.type == S5_NET_MSG_LISTEN_ACK) {
            int32_t lid = fh.handle;
            int32_t rc = 0;
            if (fh.len >= 4u) net_copy_from_rx(&rc, rx_tmp, 4u);
            if (rc != 0 && lid >= 0 && (uint32_t)lid < S5_NET_MAX_LISTENERS) {
                s5_net_event_cb cb = 0;
                void *ctx = 0;
                s5_mutex_lock(&s_net.tx_lock);
                if (s_net.listeners[lid].used) {
                    cb  = s_net.listeners[lid].on_event;
                    ctx = s_net.listeners[lid].ctx;
                    net_cb_publish_locked((const void *)cb);
                    s_net.listeners[lid].used      = 0u;
                    s_net.listeners[lid].on_accept = 0;
                    s_net.listeners[lid].on_event  = 0;
                    s_net.listeners[lid].ctx       = 0;
                }
                s5_mutex_unlock(&s_net.tx_lock);
                if (cb) { cb(ctx, lid, S5_NET_EV_CLOSED, 0, 0u); net_cb_clear(); }
            }
        } else if (fh.type == S5_NET_MSG_ACCEPT_EV && fh.len >= sizeof(S5NetAcceptEv)) {
            S5NetAcceptEv ev;
            net_copy_from_rx(&ev, rx_tmp, (uint32_t)sizeof(ev));

            int32_t cid = fh.handle;
            int32_t lid = ev.listener_id;
            if (cid >= 0 && (uint32_t)cid < S5_NET_INBOUND_MAX &&
                lid >= 0 && (uint32_t)lid < S5_NET_MAX_LISTENERS) {
                /* If a prior conn on this inbound slot hadn't received CLOSED yet, close it cleanly first */
                s5_net_event_cb prev_cb = 0;
                void *prev_ctx = 0;
                int list_active = 0;
                s5_mutex_lock(&s_net.tx_lock);
                if (s_net.listeners[lid].used) {
                    list_active = 1;
                    if (s_net.conns[cid].used && s_net.conns[cid].auth_state != 1u && s_net.conns[cid].on_event) {
                        prev_cb  = s_net.conns[cid].on_event;
                        prev_ctx = s_net.conns[cid].ctx;
                        net_cb_publish_locked((const void *)prev_cb);
                    }
                    s_net.conns[cid].used       = 0u;
                    s_net.conns[cid].auth_state = 0u;
                    net_conn_reset_dma_fields(&s_net.conns[cid]);
                }
                s5_mutex_unlock(&s_net.tx_lock);
                if (prev_cb) { prev_cb(prev_ctx, cid, S5_NET_EV_CLOSED, 0, 0u); net_cb_clear(); }

                if (list_active) {
                    s5_net_accept_cb acc_cb = 0;
                    void *acc_ctx = 0;
                    int still_listening = 0, need_auth = 0;
                    uint8_t chal[S5_NET_LATH_CHAL_LEN];
                    uint8_t gen_nonce[S5_AUTH_NONCE_LEN];
                    s5_mutex_lock(&s_net.tx_lock);
                    int list_auth = (s_net.listeners[lid].used && s_net.listeners[lid].auth_req) ? 1 : 0;
                    s5_mutex_unlock(&s_net.tx_lock);
                    if (list_auth)
                        s5_auth_gen_nonce(gen_nonce);

                    s5_mutex_lock(&s_net.tx_lock);
                    if (s_net.listeners[lid].used) {
                        if (s_net.listeners[lid].auth_req) {
                            if (s_net.auth_slots && list_auth) {
                                s_net.conns[cid].used       = 1u;
                                s_net.conns[cid].auth_state = 1u;
                                s_net.conns[cid].on_event   = s_net.listeners[lid].on_event;
                                s_net.conns[cid].ctx        = s_net.listeners[lid].ctx;
                                net_conn_reset_dma_fields(&s_net.conns[cid]);
                                S5NetAuthSlot *as = &s_net.auth_slots[cid];
                                as->peer_ip    = ev.peer_ipv4_be;
                                as->peer_port  = ev.peer_port;
                                as->lid        = (int8_t)lid;
                                as->rx_len     = 0u;
                                as->start_ms   = s5_sys_tick_ms();
                                as->auth_epoch = s5_auth_get_epoch();
                                for (uint32_t i = 0u; i < S5_AUTH_NONCE_LEN; ++i)
                                    as->nonce[i] = gen_nonce[i];
                                chal[0] = 'L'; chal[1] = 'A'; chal[2] = 'T'; chal[3] = 'H';
                                chal[4] = 1u; chal[5] = 0x01u; chal[6] = 0u; chal[7] = 0u;
                                for (uint32_t i = 0u; i < S5_AUTH_NONCE_LEN; ++i)
                                    chal[8u + i] = gen_nonce[i];
                                need_auth = 1;
                                still_listening = 1;
                            } else {
                                /* Fail closed if auth_slots unavailable or listener flipped to auth_req */
                                s_net.conns[cid].used       = 0u;
                                s_net.conns[cid].auth_state = 0u;
                                still_listening = 0;
                            }
                        } else {
                            s_net.conns[cid].used       = 1u;
                            s_net.conns[cid].auth_state = 0u;
                            s_net.conns[cid].on_event   = s_net.listeners[lid].on_event;
                            s_net.conns[cid].ctx        = s_net.listeners[lid].ctx;
                            net_conn_reset_dma_fields(&s_net.conns[cid]);
                            acc_cb  = s_net.listeners[lid].on_accept;
                            acc_ctx = s_net.listeners[lid].ctx;
                            net_cb_publish_locked((const void *)acc_cb);
                            still_listening = 1;
                        }
                    }
                    s5_mutex_unlock(&s_net.tx_lock);
                    if (still_listening) {
                        if (need_auth) {
                            if (net_tx_push(S5_NET_MSG_SEND_DATA, cid, chal, S5_NET_LATH_CHAL_LEN) != S5_NET_OK)
                                net_auth_drop_conn(cid, 0u, 0u);
                        } else if (acc_cb) {
                            acc_cb(acc_ctx, lid, cid, ev.peer_ipv4_be, ev.peer_port);
                            net_cb_clear();
                        }
                    } else {
                        (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, cid, 0, 0u);
                    }
                } else {
                    (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, cid, 0, 0u);
                }
            } else if (cid >= 0 && (uint32_t)cid < S5_NET_INBOUND_MAX) {
                /* Listener already closed: tell Linux to close the orphaned inbound socket */
                (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, cid, 0, 0u);
            }
        } else if (fh.type == S5_NET_MSG_CONNECT_ACK) {
            int32_t cid = fh.handle;
            if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS) {
                int32_t rc = 0;
                void *ctx = 0;
                if (fh.len >= 4u) net_copy_from_rx(&rc, rx_tmp, 4u);
                /* Keep rx_phys_* & phys_tx_inflight intact on rc!=0 (matching CONN_CLOSED) */
                s5_net_event_cb cb = net_take_conn_cb(cid, (rc != 0), &ctx);
                if (cb) {
                    cb(ctx, cid, (rc == 0) ? S5_NET_EV_CONNECTED : S5_NET_EV_CLOSED, 0, 0u);
                    net_cb_clear();
                }
            }
        } else if (fh.type == S5_NET_MSG_RECV_DATA) {
            int32_t cid = fh.handle;
            if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS) {
                int in_auth = 0;
                s5_mutex_lock(&s_net.tx_lock);
                in_auth = (s_net.conns[cid].used && s_net.conns[cid].auth_state == 1u) ? 1 : 0;
                s5_mutex_unlock(&s_net.tx_lock);
                if (in_auth) {
                    net_auth_handle_rx(cid, rx_tmp, fh.len);
                } else if (!net_auth_maybe_revoke_conn(cid)) {
                    void *ctx = 0;
                    s5_net_event_cb cb = net_take_conn_cb(cid, 0, &ctx);
                    if (cb) { cb(ctx, cid, S5_NET_EV_DATA, rx_tmp, fh.len); net_cb_clear(); }
                }
            }
        } else if (fh.type == S5_NET_MSG_CONN_CLOSED) {
            int32_t cid = fh.handle;
            if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS) {
                int in_auth = 0;
                s5_mutex_lock(&s_net.tx_lock);
                if (s_net.conns[cid].auth_state == 1u) {
                    in_auth = 1;
                    s_net.conns[cid].used       = 0u;
                    s_net.conns[cid].auth_state = 0u;
                    s_net.conns[cid].on_event   = 0;
                    s_net.conns[cid].ctx        = 0;
                } else {
                    s_net.conns[cid].auth_state = 0u;
                }
                s5_mutex_unlock(&s_net.tx_lock);
                if (!in_auth) {
                    void *ctx = 0;
                    /* Keep rx_phys_* & phys_tx_inflight intact so trailing DMA DONE still invalidates cache */
                    s5_net_event_cb cb = net_take_conn_cb(cid, 1, &ctx);
                    if (cb) { cb(ctx, cid, S5_NET_EV_CLOSED, 0, 0u); net_cb_clear(); }
                }
            }
        } else if (fh.type == S5_NET_MSG_UDP_ACK) {
            int32_t uid = fh.handle;
            if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP) {
                int32_t rc = 0;
                uint16_t bport = 0u;
                int has_bport = 0;
                if (fh.len >= sizeof(S5NetUdpAck)) {
                    S5NetUdpAck ack;
                    net_copy_from_rx(&ack, rx_tmp, (uint32_t)sizeof(ack));
                    rc = ack.rc; bport = ack.bound_port; has_bport = 1;
                } else if (fh.len >= 4u) {
                    net_copy_from_rx(&rc, rx_tmp, 4u);
                }
                s5_net_udp_cb cb = 0;
                void *ctx = 0;
                s5_mutex_lock(&s_net.tx_lock);
                if (s_net.udps[uid].used) {
                    if (rc != 0) {
                        cb  = s_net.udps[uid].on_event;
                        ctx = s_net.udps[uid].ctx;
                        net_cb_publish_locked((const void *)cb);
                        s_net.udps[uid].used       = 0u;
                        s_net.udps[uid].bound_port = 0u;
                        if (s_net.udps[uid].phys_tx_inflight == 0u) {
                            s_net.udps[uid].on_event = 0;
                            s_net.udps[uid].ctx      = 0;
                        }
                    } else if (has_bport) {
                        s_net.udps[uid].bound_port = bport;
                    }
                }
                s5_mutex_unlock(&s_net.tx_lock);
                if (cb) { cb(ctx, uid, S5_NET_EV_CLOSED, 0u, 0u, 0, 0u); net_cb_clear(); }
            }
        } else if (fh.type == S5_NET_MSG_SEND_PHYS_DONE && fh.len >= sizeof(S5NetSendPhysDone)) {
            S5NetSendPhysDone done;
            net_copy_from_rx(&done, rx_tmp, (uint32_t)sizeof(done));
            int32_t h = fh.handle;
            if (done.proto == S5_NET_ZC_PROTO_TCP) {
                /* Deliver PHYS_DONE even if the conn closed mid-DMA so owner can safely release buffer */
                if (h >= 0 && (uint32_t)h < S5_NET_MAX_CONNS) {
                    s5_net_event_cb cb = 0;
                    void *ctx = 0;
                    s5_mutex_lock(&s_net.tx_lock);
                    if (s_net.conns[h].phys_tx_inflight > 0u)
                        s_net.conns[h].phys_tx_inflight--;
                    cb  = s_net.conns[h].on_event;
                    ctx = s_net.conns[h].ctx;
                    net_cb_publish_locked((const void *)cb);
                    s5_mutex_unlock(&s_net.tx_lock);
                    if (cb) {
                        cb(ctx, h, S5_NET_EV_PHYS_DONE, (const uint8_t *)&done, (uint32_t)sizeof(done));
                        net_cb_clear();
                    }
                }
            } else if (done.proto == S5_NET_ZC_PROTO_UDP) {
                if (h >= 0 && (uint32_t)h < S5_NET_MAX_UDP) {
                    s5_net_udp_cb cb = 0;
                    void *ctx = 0;
                    s5_mutex_lock(&s_net.tx_lock);
                    if (s_net.udps[h].phys_tx_inflight > 0u)
                        s_net.udps[h].phys_tx_inflight--;
                    if (s_net.udps[h].on_event) {
                        cb  = s_net.udps[h].on_event;
                        ctx = s_net.udps[h].ctx;
                        net_cb_publish_locked((const void *)cb);
                    }
                    if (!s_net.udps[h].used && s_net.udps[h].phys_tx_inflight == 0u) {
                        s_net.udps[h].on_event = 0;
                        s_net.udps[h].ctx      = 0;
                    }
                    s5_mutex_unlock(&s_net.tx_lock);
                    if (cb) {
                        cb(ctx, h, S5_NET_EV_PHYS_DONE, 0u, 0u, (const uint8_t *)&done, (uint32_t)sizeof(done));
                        net_cb_clear();
                    }
                }
            }
        } else if (fh.type == S5_NET_MSG_RECV_PHYS_DONE && fh.len >= sizeof(S5NetRecvPhysDone)) {
            S5NetRecvPhysDone done;
            net_copy_from_rx(&done, rx_tmp, (uint32_t)sizeof(done));
            int32_t cid = fh.handle;
            if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS) {
                uint32_t rva = 0u, max_rln = 0u;
                int matched = 0;
                s5_net_event_cb cb = 0;
                void *ctx = 0;
                s5_mutex_lock(&s_net.tx_lock);
                if (s_net.conns[cid].rx_phys_active &&
                    done.token == s_net.conns[cid].rx_phys_token) {
                    matched = 1;
                    rva     = s_net.conns[cid].rx_phys_va;
                    max_rln = s_net.conns[cid].rx_phys_len;
                    cb      = s_net.conns[cid].on_event;
                    ctx     = s_net.conns[cid].ctx;
                    net_cb_publish_locked((const void *)cb);
                    s_net.conns[cid].rx_phys_active = 0u;
                    s_net.conns[cid].rx_phys_va     = 0u;
                    s_net.conns[cid].rx_phys_len    = 0u;
                    s_net.conns[cid].rx_phys_token  = 0u;
                }
                s5_mutex_unlock(&s_net.tx_lock);
                if (matched) {
#ifndef S5_HOST_TEST
                    uint32_t rln = (done.bytes_or_err > 0) ? (uint32_t)done.bytes_or_err : max_rln;
                    if (rln > max_rln) rln = max_rln;
                    /* Use DCCIMVAC (never DCIMVAC!) so sibling dirty words sharing a partial 64B tail
                     * line with an unpadded recv length are NEVER discarded! */
                    if (rva != 0u && rva < 0x40000000u && rln > 0u)
                        s5_dcache_clean_inv(rva, rln);
#else
                    (void)rva; (void)max_rln;
#endif
                    if (cb) {
                        cb(ctx, cid, S5_NET_EV_RECV_PHYS_DONE, (const uint8_t *)&done, (uint32_t)sizeof(done));
                        net_cb_clear();
                    }
                }
            }
        } else if (fh.type == S5_NET_MSG_UDP_RECV && fh.len >= sizeof(S5NetUdpDgramHdr)) {
            int32_t uid = fh.handle;
            if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP) {
                S5NetUdpDgramHdr dh;
                void *ctx = 0;
                net_copy_from_rx(&dh, rx_tmp, (uint32_t)sizeof(dh));
                s5_net_udp_cb cb = net_take_udp_cb(uid, &ctx);
                if (cb) {
                    cb(ctx, uid, S5_NET_EV_UDP_RECV, dh.peer_ipv4_be, dh.peer_port,
                       rx_tmp + sizeof(dh), (uint32_t)fh.len - (uint32_t)sizeof(dh));
                    net_cb_clear();
                }
            }
        } else if (fh.type == S5_NET_MSG_ZC_RX && fh.len >= sizeof(S5NetZcDesc)) {
            S5NetZcDesc desc;
            net_copy_from_rx(&desc, rx_tmp, (uint32_t)sizeof(desc));
            if (desc.slot_id < S5_NET_ZC_RX_SLOTS) {
                if (desc.len <= S5_NET_ZC_SLOT_SIZE) {
                    uint8_t *buf = net_zc_rx_ptr(desc.slot_id);
#ifndef S5_HOST_TEST
                    if (desc.len > 0u)
                        s5_dcache_inval((uint32_t)(uintptr_t)buf, desc.len);
#endif
                    s_net.zc_rx_cur_slot     = (int32_t)desc.slot_id;
                    s_net.zc_rx_cur_retained = 0u;
                    if (desc.proto == S5_NET_ZC_PROTO_TCP) {
                        int32_t cid = fh.handle;
                        if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS) {
                            int in_auth = 0;
                            s5_mutex_lock(&s_net.tx_lock);
                            in_auth = (s_net.conns[cid].used && s_net.conns[cid].auth_state == 1u) ? 1 : 0;
                            s5_mutex_unlock(&s_net.tx_lock);
                            if (in_auth) {
                                net_auth_handle_rx(cid, buf, desc.len);
                            } else if (!net_auth_maybe_revoke_conn(cid)) {
                                void *ctx = 0;
                                s5_net_event_cb cb = net_take_conn_cb(cid, 0, &ctx);
                                if (cb) { cb(ctx, cid, S5_NET_EV_DATA, buf, desc.len); net_cb_clear(); }
                            }
                        }
                    } else if (desc.proto == S5_NET_ZC_PROTO_UDP) {
                        int32_t uid = fh.handle;
                        if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP) {
                            void *ctx = 0;
                            s5_net_udp_cb cb = net_take_udp_cb(uid, &ctx);
                            if (cb) {
                                cb(ctx, uid, S5_NET_EV_UDP_RECV, desc.peer_ipv4_be, desc.peer_port, buf, desc.len);
                                net_cb_clear();
                            }
                        }
                    }
                    s_net.zc_rx_cur_slot = -1;
                    if (!s_net.zc_rx_cur_retained)
                        net_zc_rx_release_raw((int32_t)desc.slot_id);
                } else {
                    net_zc_rx_release_raw((int32_t)desc.slot_id);
                }
            }
        } else if (fh.type == S5_NET_MSG_BT_STATUS && fh.len >= sizeof(S5BtStatus)) {
            net_copy_from_rx(&s_net.bt_status, rx_tmp, (uint32_t)sizeof(S5BtStatus));
            bt_dispatch_event(S5_BT_EV_STATUS, &s_net.bt_status, (uint32_t)sizeof(S5BtStatus));
        } else if (fh.type == S5_NET_MSG_BT_ADV_EV && fh.len >= sizeof(S5BtAdvReport)) {
            bt_dispatch_event(S5_BT_EV_ADV_REPORT, rx_tmp, (uint32_t)sizeof(S5BtAdvReport));
        } else if (fh.type == S5_NET_MSG_BT_HCI_RX && fh.len > 0u) {
            bt_dispatch_event(S5_BT_EV_HCI_RX, rx_tmp, (uint32_t)fh.len);
        } else if (fh.type == S5_NET_MSG_WIFI_SCAN_RES && fh.len >= sizeof(S5NetWifiScanResult)) {
            s5_net_wifi_scan_cb scb = 0;
            void *sctx = 0;
            s5_mutex_lock(&s_net.tx_lock);
            if (s_net.wifi_scan_cb) {
                scb  = s_net.wifi_scan_cb;
                sctx = s_net.wifi_scan_ctx;
                net_cb_publish_locked((const void *)scb);
            }
            s5_mutex_unlock(&s_net.tx_lock);
            if (scb) {
                scb(sctx, (const S5NetWifiScanResult *)(const void *)rx_tmp);
                net_cb_clear();
            }
        } else if (fh.type == S5_NET_MSG_DEBUG_LOG && fh.len > 0u) {
            net_ingest_debug_log(rx_tmp, fh.len, (fh.handle != 0) ? 1 : 0);
        } else if (fh.type == S5_NET_MSG_C3_EXEC_OUT && fh.len > 0u) {
            s5_net_c3_exec_cb cb = 0;
            void *cctx = 0;
            s5_mutex_lock(&s_net.tx_lock);
            if (s_net.c3_exec_cb && (uint32_t)fh.handle == s_net.c3_exec_seq) {
                cb   = s_net.c3_exec_cb;
                cctx = s_net.c3_exec_ctx;
                net_cb_publish_locked((const void *)cb);
            }
            s5_mutex_unlock(&s_net.tx_lock);
            if (cb) { cb(cctx, (uint32_t)fh.handle, 0, 0, rx_tmp, fh.len); net_cb_clear(); }
        } else if (fh.type == S5_NET_MSG_C3_EXEC_DONE) {
            int32_t rc = 0;
            if (fh.len >= 4u) net_copy_from_rx(&rc, rx_tmp, 4u);
            s5_net_c3_exec_cb cb = 0;
            void *cctx = 0;
            s5_mutex_lock(&s_net.tx_lock);
            if (s_net.c3_exec_cb && (uint32_t)fh.handle == s_net.c3_exec_seq) {
                cb   = s_net.c3_exec_cb;
                cctx = s_net.c3_exec_ctx;
                net_cb_publish_locked((const void *)cb);
                s_net.c3_exec_cb  = 0;
                s_net.c3_exec_ctx = 0;
            }
            s5_mutex_unlock(&s_net.tx_lock);
            if (cb) { cb(cctx, (uint32_t)fh.handle, 1, rc, 0, 0u); net_cb_clear(); }
        } else if (fh.type == S5_NET_MSG_BUDP_OPEN_ACK && fh.len >= sizeof(S5NetUdpAck)) {
            int32_t bid = fh.handle;
            if (bid >= 0 && (uint32_t)bid < S5_NET_MAX_BUDP) {
                S5NetUdpAck ack;
                net_copy_from_rx(&ack, rx_tmp, (uint32_t)sizeof(ack));
                s5_net_budp_cb cb = 0;
                void *bctx = 0;
                uint32_t ev = 0u;
                s5_mutex_lock(&s_net.tx_lock);
                s_net.budps[bid].open_pending = 0u;
                if (s_net.budps[bid].used) {
                    cb   = s_net.budps[bid].on_event;
                    bctx = s_net.budps[bid].ctx;
                    net_cb_publish_locked((const void *)cb);
                    if (ack.rc != 0) {
                        s_net.budps[bid].used       = 0u;
                        s_net.budps[bid].bound_port = 0u;
                        if (s_net.budps[bid].xfer_mode == 0u)
                            net_budp_reset_slot(&s_net.budps[bid]);
                        ev = S5_NET_EV_BUDP_CLOSED;
                    } else {
                        s_net.budps[bid].bound_port = ack.bound_port;
                        ev = S5_NET_EV_BUDP_OPENED;
                    }
                }
                s5_mutex_unlock(&s_net.tx_lock);
                if (ev != 0u && cb) { cb(bctx, bid, ev, 0); net_cb_clear(); }
            }
        } else if ((fh.type == S5_NET_MSG_BUDP_TX_DONE || fh.type == S5_NET_MSG_BUDP_RX_DONE) &&
                   fh.len >= sizeof(S5NetBudpDone)) {
            S5NetBudpDone done;
            net_copy_from_rx(&done, rx_tmp, (uint32_t)sizeof(done));
            int32_t bid = fh.handle;
            int is_rx = (fh.type == S5_NET_MSG_BUDP_RX_DONE) ? 1 : 0;
            if (bid >= 0 && (uint32_t)bid < S5_NET_MAX_BUDP) {
                uint32_t rva = 0u, max_rln = 0u;
                int matched = 0;
                s5_net_budp_cb cb = 0;
                void *bctx = 0;
                s5_mutex_lock(&s_net.tx_lock);
                if (s_net.budps[bid].xfer_mode == (is_rx ? 2u : 1u) &&
                    done.token == s_net.budps[bid].xfer_token) {
                    matched = 1;
                    rva     = s_net.budps[bid].xfer_va;
                    max_rln = s_net.budps[bid].xfer_len;
                    cb      = s_net.budps[bid].on_event;
                    bctx    = s_net.budps[bid].ctx;
                    net_cb_publish_locked((const void *)cb);
                    s_net.budps[bid].xfer_mode  = 0u;
                    s_net.budps[bid].xfer_va    = 0u;
                    s_net.budps[bid].xfer_len   = 0u;
                    s_net.budps[bid].xfer_token = 0u;
                    if (!s_net.budps[bid].used) {
                        s_net.budps[bid].owner_slot = -1;
                        s_net.budps[bid].on_event   = 0;
                        s_net.budps[bid].ctx        = 0;
                    }
                }
                s5_mutex_unlock(&s_net.tx_lock);
                if (matched) {
#ifndef S5_HOST_TEST
                    if (is_rx && rva != 0u && rva < 0x40000000u) {
                        uint32_t rln = (done.bytes_or_err > 0) ? (uint32_t)done.bytes_or_err : max_rln;
                        if (rln > max_rln) rln = max_rln;
                        if (rln > 0u) s5_dcache_clean_inv(rva, rln);
                    }
#else
                    (void)rva; (void)max_rln;
#endif
                    if (cb) {
                        cb(bctx, bid, is_rx ? S5_NET_EV_BUDP_RX_DONE : S5_NET_EV_BUDP_TX_DONE, &done);
                        net_cb_clear();
                    }
                }
            }
        } else if (fh.type == S5_NET_MSG_BUDP_CLOSED) {
            int32_t bid = fh.handle;
            if (bid >= 0 && (uint32_t)bid < S5_NET_MAX_BUDP) {
                s5_net_budp_cb cb = 0;
                void *bctx = 0;
                s5_mutex_lock(&s_net.tx_lock);
                if (s_net.budps[bid].used) {
                    cb   = s_net.budps[bid].on_event;
                    bctx = s_net.budps[bid].ctx;
                    net_cb_publish_locked((const void *)cb);
                    s_net.budps[bid].used         = 0u;
                    s_net.budps[bid].open_pending = 0u;
                    s_net.budps[bid].bound_port   = 0u;
                    if (s_net.budps[bid].xfer_mode == 0u)
                        net_budp_reset_slot(&s_net.budps[bid]);
                }
                s5_mutex_unlock(&s_net.tx_lock);
                if (cb) { cb(bctx, bid, S5_NET_EV_BUDP_CLOSED, 0); net_cb_clear(); }
            }
        }
    }
    /* Deliver periodic tick ONLY to currently active TCP/UDP sockets (0 overhead when idle;
     * drives KCP ikcp_update() timers on UDP sockets automatically!) */
    if (s_net.enabled) {
        uint32_t now_ms = s5_sys_tick_ms();
        uint32_t cur_ep = s5_auth_get_epoch();
        for (uint32_t i = 0u; i < S5_NET_INBOUND_MAX; ++i) {
            int timed_out = 0, revoked = 0;
            s5_net_event_cb rcb = 0;
            void *rctx = 0;
            s5_mutex_lock(&s_net.tx_lock);
            if (s_net.enabled && s_net.auth_slots && s_net.conns[i].used) {
                if (s_net.conns[i].auth_state == 1u &&
                    (int32_t)(now_ms - s_net.auth_slots[i].start_ms) >= (int32_t)S5_NET_LATH_TIMEOUT_MS) {
                    s_net.conns[i].used       = 0u;
                    s_net.conns[i].auth_state = 0u;
                    s_net.conns[i].on_event   = 0;
                    s_net.conns[i].ctx        = 0;
                    timed_out = 1;
                } else if (s_net.conns[i].auth_state == 2u &&
                           s_net.auth_slots[i].auth_epoch != cur_ep) {
                    rcb  = s_net.conns[i].on_event;
                    rctx = s_net.conns[i].ctx;
                    net_cb_publish_locked((const void *)rcb);
                    s_net.conns[i].used       = 0u;
                    s_net.conns[i].auth_state = 0u;
                    revoked = 1;
                }
            }
            s5_mutex_unlock(&s_net.tx_lock);
            if (timed_out)
                (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, (int32_t)i, 0, 0u);
            else if (revoked) {
                (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, (int32_t)i, 0, 0u);
                if (rcb) { rcb(rctx, (int32_t)i, S5_NET_EV_CLOSED, 0, 0u); net_cb_clear(); }
            }
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
            void *ctx = 0;
            s5_net_event_cb cb = net_take_conn_cb((int32_t)i, 0, &ctx);
            if (cb) { cb(ctx, (int32_t)i, S5_NET_EV_TICK, 0, 0u); net_cb_clear(); }
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
            void *ctx = 0;
            s5_net_udp_cb cb = net_take_udp_cb((int32_t)i, &ctx);
            if (cb) { cb(ctx, (int32_t)i, S5_NET_EV_TICK, 0u, 0u, 0, 0u); net_cb_clear(); }
        }
    }
    __sync_lock_release(&s_net.poll_busy);
    return processed;
}
