/* Lumix DC-S5 (MC801 V2.9) General-Purpose Cross-CPU Network Layer (RTOS Core)
 *
 * Ultra-lean (~2.5 KB .text, ~400 B .bss) transport over:
 *   - Control doorbell : Panasonic ICC Ch2 (0xC002 -> CPU3 /dev/icc2 via SGI14)
 *   - Data plane       : 384 KiB shared-memory dual ring + ZC pools @ 0x87A00000
 *
 * Strict Zero-Overhead Guarantee when disabled:
 *   - s5_net_poll() returns on its first branch (if (!s_net.enabled) return 0;)
 *   - Zero ICC writes, zero SHM touches, zero sockets while disabled.
 */
#include "s5_net_abi.h"
#include "s5_bt_abi.h"
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"
#include "s5_sdk.h"

typedef struct {
    uint8_t          used;
    uint8_t          pad;
    uint16_t         port;
    s5_net_accept_cb on_accept;
    s5_net_event_cb  on_event;
    void            *ctx;
} S5NetListener;

typedef struct {
    uint8_t         used;
    uint8_t         pad[3];
    s5_net_event_cb on_event;
    void           *ctx;
} S5NetConn;

typedef struct {
    uint8_t       used;
    uint8_t       pad;
    uint16_t      bound_port;
    s5_net_udp_cb on_event;
    void         *ctx;
} S5NetUdp;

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
    uint8_t       no_daemon;
    uint8_t       mt6630_pwr_stage; /* 0=idle, 1=wait 50ms ramp, 2=wait 155ms XO */
    uint8_t       bt_async_pending; /* 1 when BT_CTRL(1) awaits async MT6630 stage 2 */
    uint8_t       bt_async_flags;
    uint8_t       stale_obs_active; /* Non-blocking stale linux_ready observer */
    uint8_t       mt6630_sync_waiters; /* In-flight synchronous net_mt6630_hw_power_on() callers */
    uint8_t       pad0;
    uint32_t      mt6630_pwr_ts_ms;
    uint32_t      stale_ticks_snap;
    uint32_t      stale_ticks_ms;
    volatile uint32_t poll_busy;
    S5TaskMutex   en_lock;  /* Serializes s5_net_set_enabled() across uiTSK & key task */
    S5TaskMutex   tx_lock;
    S5TaskMutex   pwr_lock; /* Serializes async net_mt6630_poll_async vs sync power/BT toggles */
    uint64_t      zc_rx_retained_mask;
    S5NetListener listeners[S5_NET_MAX_LISTENERS];
    S5NetConn     conns[S5_NET_MAX_CONNS];
    S5NetUdp      udps[S5_NET_MAX_UDP];
    S5BtListener  bt_listeners[S5_BT_MAX_LISTENERS];
    S5BtStatus    bt_status;
} S5NetCoreState;

#define S5_NET_ENABLE_RETRY_TICKS 100u /* ~1.0s between cold-boot ICC_ENABLE retries */
#define S5_NET_ENABLE_RETRY_MAX     2u /* initial + 2 retries = 3 slots << 8-slot global icc_localbuf */

static S5NetCoreState s_net;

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

static int net_tx_push(uint16_t type, int32_t handle, const void *payload, uint16_t len);
static void bt_dispatch_event(uint32_t ev_type, const void *data, uint32_t len);

/* Push BT_CTRL(1) strictly OUTSIDE pwr_lock so net_icc_kick() (up to 50 ms) never stalls pwr_lock.
 * If TX ring is temporarily full, re-arm bt_async_pending so net_mt6630_poll_async() retries. */
static void net_mt6630_flush_async_bt(uint8_t bt_flags) {
    S5BtCtrlReq req;
    req.enable   = 1u;
    req.flags    = bt_flags;
    req.reserved = 0u;
    if (net_tx_push(S5_NET_MSG_BT_CTRL, 0, &req, (uint16_t)sizeof(req)) == S5_NET_OK) {
        s_net.bt_status.enabled = 1u;
    } else {
        s5_mutex_lock(&s_net.pwr_lock);
        if (s_net.enabled && s_net.bt_refcnt > 0u && s_net.mt6630_hw_on) {
            s_net.bt_async_pending = 1u;
            s_net.bt_async_flags   = bt_flags;
        }
        s5_mutex_unlock(&s_net.pwr_lock);
    }
}

static int net_mt6630_hw_power_on(void) {
    int     send_bt  = 0;
    uint8_t bt_flags = 0u;
#ifdef S5_HOST_TEST
    s5_mutex_lock(&s_net.pwr_lock);
    if (!s_net.mt6630_hw_on) {
        s_net.mt6630_hw_on     = 1u;
        s_net.mt6630_pwr_stage = 0u;
    }
    if (s_net.bt_async_pending) {
        send_bt  = 1;
        bt_flags = s_net.bt_async_flags;
        s_net.bt_async_pending = 0u;
    }
    s5_mutex_unlock(&s_net.pwr_lock);
    if (send_bt) net_mt6630_flush_async_bt(bt_flags);
    return S5_NET_OK;
#else
    s5_mutex_lock(&s_net.pwr_lock);
    if (s_net.mt6630_hw_on) {
        if (s_net.bt_async_pending) {
            send_bt  = 1;
            bt_flags = s_net.bt_async_flags;
            s_net.bt_async_pending = 0u;
        }
        s5_mutex_unlock(&s_net.pwr_lock);
        if (send_bt) net_mt6630_flush_async_bt(bt_flags);
        return S5_NET_OK;
    }
    if (s_net.mt6630_sync_waiters < 255u) s_net.mt6630_sync_waiters++;
    if (s_net.mt6630_pwr_stage == 0u) {
        if (*(volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK != 0u) {
            if (s_net.mt6630_sync_waiters > 0u) s_net.mt6630_sync_waiters--;
            s5_mutex_unlock(&s_net.pwr_lock);
            return S5_NET_ERR_BUSY;
        }
        (void)s5_fw_pmic_gpio_set(0x00010000u, 1u);
        (void)s5_fw_wlan_pwr_rail(1u);
        s_net.mt6630_pwr_stage = 1u;
        s_net.mt6630_pwr_ts_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
    }
    if (s_net.mt6630_pwr_stage == 1u) {
        /* Never sleep while holding pwr_lock; re-verify stage after waking */
        s5_mutex_unlock(&s_net.pwr_lock);
        (void)s5_fw_rtos_dly_tsk(50u);
        s5_mutex_lock(&s_net.pwr_lock);
        if (s_net.mt6630_hw_on) {
            if (s_net.bt_async_pending) {
                send_bt  = 1;
                bt_flags = s_net.bt_async_flags;
                s_net.bt_async_pending = 0u;
            }
            if (s_net.mt6630_sync_waiters > 0u) s_net.mt6630_sync_waiters--;
            s5_mutex_unlock(&s_net.pwr_lock);
            if (send_bt) net_mt6630_flush_async_bt(bt_flags);
            return S5_NET_OK;
        }
        if (s_net.mt6630_pwr_stage == 0u) {
            if (s_net.mt6630_sync_waiters > 0u) s_net.mt6630_sync_waiters--;
            s5_mutex_unlock(&s_net.pwr_lock);
            return S5_NET_ERR_BUSY;
        }
        if (s_net.mt6630_pwr_stage == 1u) {
            (void)s5_fw_pmic_gpio_set(0x00010000u, 0u);
            s_net.mt6630_pwr_stage = 2u;
            s_net.mt6630_pwr_ts_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
        }
    }
    if (s_net.mt6630_pwr_stage == 2u) {
        s5_mutex_unlock(&s_net.pwr_lock);
        (void)s5_fw_rtos_dly_tsk(155u);
        s5_mutex_lock(&s_net.pwr_lock);
        if (s_net.mt6630_hw_on) {
            if (s_net.bt_async_pending) {
                send_bt  = 1;
                bt_flags = s_net.bt_async_flags;
                s_net.bt_async_pending = 0u;
            }
            if (s_net.mt6630_sync_waiters > 0u) s_net.mt6630_sync_waiters--;
            s5_mutex_unlock(&s_net.pwr_lock);
            if (send_bt) net_mt6630_flush_async_bt(bt_flags);
            return S5_NET_OK;
        }
        if (s_net.mt6630_pwr_stage != 2u) {
            if (s_net.mt6630_sync_waiters > 0u) s_net.mt6630_sync_waiters--;
            s5_mutex_unlock(&s_net.pwr_lock);
            return S5_NET_ERR_BUSY;
        }
        *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_PAD_CTRL &= ~0x7Fu;
        *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_DRV_B48   = 0x00130700u;
        *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_DRV_B44   = 0x00130700u;
        s_net.mt6630_hw_on     = 1u;
        s_net.mt6630_pwr_stage = 0u;
        S5_LOG("[net] MT6630 HW power ON\n");
        if (s_net.bt_async_pending) {
            send_bt  = 1;
            bt_flags = s_net.bt_async_flags;
            s_net.bt_async_pending = 0u;
        }
    }
    int ok = s_net.mt6630_hw_on ? S5_NET_OK : S5_NET_ERR_BUSY;
    if (s_net.mt6630_sync_waiters > 0u) s_net.mt6630_sync_waiters--;
    s5_mutex_unlock(&s_net.pwr_lock);
    if (send_bt) net_mt6630_flush_async_bt(bt_flags);
    return ok;
#endif
}

static void net_mt6630_poll_async(void) {
#ifndef S5_HOST_TEST
    if (s_net.mt6630_pwr_stage == 0u && !s_net.bt_async_pending) return;
    /* Strictly non-blocking trylock so uiTSK never stalls behind a key-task toggle */
    if (!s5_mutex_trylock_bounded(&s_net.pwr_lock, 0u)) return;
    int     send_bt    = 0;
    int     abort_busy = 0;
    uint8_t bt_flags   = 0u;
    if (s_net.mt6630_hw_on) {
        /* Retry path if a previous net_tx_push(BT_CTRL) returned S5_NET_ERR_FULL */
        if (s_net.bt_async_pending) {
            send_bt  = 1;
            bt_flags = s_net.bt_async_flags;
            s_net.bt_async_pending = 0u;
        }
        s5_mutex_unlock(&s_net.pwr_lock);
        if (send_bt) net_mt6630_flush_async_bt(bt_flags);
        return;
    }
    if (s_net.mt6630_pwr_stage == 0u) {
        s5_mutex_unlock(&s_net.pwr_lock);
        return;
    }
    if (*(volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK != 0u) {
        abort_busy = (s_net.bt_async_pending || s_net.bt_refcnt > 0u) ? 1 : 0;
        s_net.mt6630_pwr_stage      = 0u;
        s_net.bt_async_pending      = 0u;
        s_net.bt_refcnt             = 0u;
        s_net.bt_status.enabled     = 0u;
        s_net.bt_status.ready       = 0u;
        s_net.bt_status.advertising = 0u;
        s_net.bt_status.scanning    = 0u;
        s_net.bt_status.last_err    = S5_BT_ERR_BUSY;
        s5_mutex_unlock(&s_net.pwr_lock);
        if (abort_busy)
            bt_dispatch_event(S5_BT_EV_STATUS, &s_net.bt_status, (uint32_t)sizeof(s_net.bt_status));
        return;
    }
    uint32_t now_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
    if (now_ms != 0u) {
        if (s_net.mt6630_pwr_ts_ms == 0u) {
            s_net.mt6630_pwr_ts_ms = now_ms;
        } else if (s_net.mt6630_pwr_stage == 1u) {
            if ((int32_t)(now_ms - s_net.mt6630_pwr_ts_ms) >= 50) {
                (void)s5_fw_pmic_gpio_set(0x00010000u, 0u);
                s_net.mt6630_pwr_stage = 2u;
                s_net.mt6630_pwr_ts_ms = now_ms;
            }
        } else if (s_net.mt6630_pwr_stage == 2u) {
            if ((int32_t)(now_ms - s_net.mt6630_pwr_ts_ms) >= 155) {
                *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_PAD_CTRL &= ~0x7Fu;
                *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_DRV_B48   = 0x00130700u;
                *(volatile uint32_t *)(uintptr_t)S5_MMIO_SDIO_DRV_B44   = 0x00130700u;
                s_net.mt6630_hw_on     = 1u;
                s_net.mt6630_pwr_stage = 0u;
                S5_LOG("[net] MT6630 HW power ON\n");
                if (s_net.bt_async_pending) {
                    send_bt  = 1;
                    bt_flags = s_net.bt_async_flags;
                    s_net.bt_async_pending = 0u;
                }
            }
        }
    }
    s5_mutex_unlock(&s_net.pwr_lock);
    if (send_bt) net_mt6630_flush_async_bt(bt_flags);
#endif
}

static void net_mt6630_hw_power_off_locked(void) {
    uint8_t prev_stage = s_net.mt6630_pwr_stage;
    int had_pwr = (s_net.mt6630_hw_on != 0u || prev_stage != 0u) ? 1 : 0;
    s_net.mt6630_hw_on     = 0u;
    s_net.mt6630_pwr_stage = 0u;
    s_net.bt_async_pending = 0u;
    if (!had_pwr) return;
#ifndef S5_HOST_TEST
    if (*(volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK == 0u) {
        if (prev_stage == 1u)
            (void)s5_fw_pmic_gpio_set(0x00010000u, 0u);
        (void)s5_fw_wlan_pwr_rail(0u);
        S5_LOG("[net] MT6630 HW power OFF\n");
    }
#endif
}

static void net_mt6630_hw_power_off(void) {
    s5_mutex_lock(&s_net.pwr_lock);
    net_mt6630_hw_power_off_locked();
    s5_mutex_unlock(&s_net.pwr_lock);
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
    int rc = net_tx_push2_locked(shm, type, handle, p1, l1, p2, l2, &need_kick);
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

void s5_net_init(void) {
    /* Starts strictly DISABLED (0 overhead until explicitly enabled) */
    uint8_t *p = (uint8_t *)&s_net;
    for (uint32_t i = 0u; i < sizeof(s_net); ++i) p[i] = 0u;
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i)
        s_net.bt_listeners[i].owner_slot = -1;
}

static int net_has_boot_marker(const volatile uint8_t *shm) {
    if (!shm) return 0;
    net_dmb();
    return (*(const volatile uint32_t *)(const volatile void *)(shm + S5_NET_BOOT_MARKER_OFF) == S5_NET_BOOT_MARKER_MAGIC) ? 1 : 0;
}

int s5_net_set_enabled(int enable) {
    int want = enable ? 1 : 0;
    int async_mode = (enable == S5_NET_ENABLE_ASYNC) ? 1 : 0;
    (void)async_mode;
    if (async_mode) {
        if (!s5_mutex_trylock_bounded(&s_net.en_lock, 0u)) return S5_NET_ERR_BUSY;
    } else {
        s5_mutex_lock(&s_net.en_lock);
    }
    if (want) {
        if (s_net.enable_refcnt < 255u) s_net.enable_refcnt++;
        if (s_net.enabled) { s5_mutex_unlock(&s_net.en_lock); return S5_NET_OK; }
    } else {
        if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
        if (s_net.enable_refcnt > 0u) { s5_mutex_unlock(&s_net.en_lock); return S5_NET_OK; }
        if (!s_net.enabled) { s5_mutex_unlock(&s_net.en_lock); return S5_NET_OK; }
    }

    volatile uint8_t *shm = net_shm_base();
    if (!shm) {
        if (want && s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
        s5_mutex_unlock(&s_net.en_lock);
        return S5_NET_ERR_IO;
    }
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;

    if (want) {
        int has_marker = net_has_boot_marker(shm);
        if (s_net.no_daemon) {
            /* Once confirmed absent on plain DEVKIT_BASE, fast-refuse unless s5netd appeared */
            net_dmb();
            if (!has_marker && hdr->linux_ready == 0u) {
                if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                s5_mutex_unlock(&s_net.en_lock);
                return S5_NET_ERR_NO_DAEMON;
            }
            s_net.no_daemon = 0u;
        }
#ifndef S5_HOST_TEST
        /* Never zero active SHM while CPU3 is still tearing down a previous session.
         * However, across dram_sleep (auto-sleep) DRAM can retain stale linux_ready=1
         * with frozen linux_ticks after CPU3 suspended/restarted; recover cleanly after
         * the 2s wait if rtos_enabled==0, linux_ticks never moved, and stock netmw is off. */
        net_dmb();
        if (hdr->magic == S5_NET_SHM_MAGIC && hdr->linux_ready != 0u) {
            uint32_t ticks0 = hdr->linux_ticks;
            int stale_sleep_candidate = (hdr->rtos_enabled == 0u &&
                                         s_net.mt6630_hw_on == 0u &&
                                         s_net.mt6630_pwr_stage == 0u &&
                                         *(const volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK == 0u) ? 1 : 0;
            if (async_mode) {
                /* Strictly non-blocking (0 dly_tsk): observe frozen linux_ticks across >=80 ms */
                uint32_t now_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
                if (stale_sleep_candidate) {
                    if (now_ms != 0u && s_net.stale_obs_active && s_net.stale_ticks_snap == ticks0 &&
                        s_net.stale_ticks_ms != 0u &&
                        (int32_t)(now_ms - s_net.stale_ticks_ms) >= 80) {
                        s_net.stale_obs_active = 0u;
                        S5_LOG("[net] recovering stale linux_ready after sleep\n");
                        hdr->linux_ready = 0u;
                        net_dmb();
                    } else {
                        if (!s_net.stale_obs_active || s_net.stale_ticks_snap != ticks0 ||
                            s_net.stale_ticks_ms == 0u) {
                            s_net.stale_obs_active = 1u;
                            s_net.stale_ticks_snap = ticks0;
                            s_net.stale_ticks_ms   = now_ms;
                        }
                        if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                        s5_mutex_unlock(&s_net.en_lock);
                        return S5_NET_ERR_BUSY;
                    }
                } else {
                    s_net.stale_obs_active = 0u;
                    if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                    s5_mutex_unlock(&s_net.en_lock);
                    return S5_NET_ERR_BUSY;
                }
            } else {
                uint32_t max_w = stale_sleep_candidate ? 4u : 100u; /* 80 ms if frozen after dram_sleep, else 2000 ms */
                for (uint32_t w = 0u; w < max_w && hdr->linux_ready != 0u; ++w) {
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
                        s_net.mt6630_hw_on == 0u && s_net.mt6630_pwr_stage == 0u &&
                        *(const volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK == 0u) {
                        S5_LOG("[net] recovering stale linux_ready after sleep\n");
                        hdr->linux_ready = 0u;
                        net_dmb();
                    } else {
                        if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                        S5_LOG("[net] enable busy: CPU3 still tearing down\n");
                        s5_mutex_unlock(&s_net.en_lock);
                        return S5_NET_ERR_BUSY;
                    }
                }
            }
        }
        s_net.stale_obs_active = 0u;
#endif
        for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) s_net.listeners[i].used = 0u;
        for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i)     s_net.conns[i].used = 0u;
        for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i)       s_net.udps[i].used = 0u;
        s_net.bt_refcnt = 0u;

#ifndef S5_HOST_TEST
        /* Defensive D-Cache clean+invalidate on the cached low-VA alias (0x07A00000)
         * before writing via the uncached high-VA alias (0x87A00000); preserve boot marker. */
        s5_dcache_clean_inv(S5_NET_SHM_PHYS_ADDR - 0x80000000u, S5_NET_SHM_SIZE);
        if (has_marker) {
            *(volatile uint32_t *)(volatile void *)(shm + S5_NET_BOOT_MARKER_OFF) = S5_NET_BOOT_MARKER_MAGIC;
            net_dmb();
        }
#endif

        /* Initialize shared-memory control block cleanly; publish magic & enabled LAST */
        volatile uint8_t *hb = shm;
        for (uint32_t i = 0u; i < sizeof(S5NetShmHdr); ++i) hb[i] = 0u;
        hdr->tx_cap       = S5_NET_TX_RING_CAP;
        hdr->rx_cap       = S5_NET_RX_RING_CAP;
        hdr->version      = S5_NET_SHM_VERSION;
        net_dmb();
        hdr->magic        = S5_NET_SHM_MAGIC;
        hdr->rtos_enabled = 1u;
        net_dmb();

        s_net.enabled = 1u;
        s_net.zc_tx_cursor = 0u;
        s_net.zc_rx_retained_mask = 0u;
        s_net.enable_retry_ticks = 0u;
        s_net.enable_retry_count = 0u;
        s_net.last_linux_ready = 0u;
        net_icc_kick(S5_NET_ICC_ENABLE);
#ifndef S5_HOST_TEST
        /* Foolproof guard against plain DEVKIT_BASE (no CPU3 s5netd):
         * On real RTOS hardware (verified by live 1 ms clock 0x08AB6394 advancing across dly_tsk),
         * once camera uptime >= 8s (CPU3 Linux boot finished), wait briefly for s5netd to set
         * linux_ready=1 (<50 ms on DEVKIT_NET). If absent, refuse immediately with S5_NET_ERR_NO_DAEMON
         * so MT6630 is never powered on and UI toggles roll back cleanly! */
        net_dmb();
        if (!async_mode && hdr->linux_ready == 0u) {
            uint32_t t0 = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
            (void)s5_fw_rtos_dly_tsk(20u);
            uint32_t t1 = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
            net_dmb();
            if (hdr->linux_ready == 0u && t1 != t0 && t0 >= 8000u) {
                uint32_t max_steps = has_marker ? 75u : 30u; /* 1500 ms if marker seen, else 600 ms */
                for (uint32_t w = 1u; w < max_steps && hdr->linux_ready == 0u; ++w) {
                    if (w == 15u) net_icc_kick(S5_NET_ICC_ENABLE);
                    (void)s5_fw_rtos_dly_tsk(20u);
                    net_dmb();
                }
                if (hdr->linux_ready == 0u) {
                    hdr->rtos_enabled = 0u;
                    net_dmb();
                    s_net.enabled = 0u;
                    if (s_net.enable_refcnt > 0u) s_net.enable_refcnt--;
                    s_net.no_daemon = 1u;
                    S5_LOG("[net] REFUSED: CPU3 s5netd absent (requires DEVKIT_NET base)\n");
                    s5_mutex_unlock(&s_net.en_lock);
                    return S5_NET_ERR_NO_DAEMON;
                }
            }
        }
#endif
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
        for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
            s_net.listeners[i].used = 0u;
            s_net.listeners[i].on_accept = 0;
            s_net.listeners[i].on_event = 0;
            s_net.listeners[i].ctx = 0;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
            s_net.conns[i].used = 0u;
            s_net.conns[i].on_event = 0;
            s_net.conns[i].ctx = 0;
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
            s_net.udps[i].used = 0u;
            s_net.udps[i].on_event = 0;
            s_net.udps[i].ctx = 0;
        }
        for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
            s_net.bt_listeners[i].used       = 0u;
            s_net.bt_listeners[i].owner_slot = -1;
            s_net.bt_listeners[i].on_event   = 0;
            s_net.bt_listeners[i].ctx        = 0;
        }
        s_net.zc_rx_retained_mask = 0u;
        s_net.last_linux_ready = 0u;
        s5_mutex_lock(&s_net.pwr_lock);
        s_net.bt_refcnt        = 0u;
        s_net.bt_async_pending = 0u;
        s_net.stale_obs_active = 0u;
        s5_mutex_unlock(&s_net.pwr_lock);
        uint8_t *bp = (uint8_t *)&s_net.bt_status;
        for (uint32_t i = 0u; i < sizeof(s_net.bt_status); ++i) bp[i] = 0u;
        uint32_t was_linux_ready = hdr->linux_ready;
        hdr->rtos_enabled = 0u;
        net_dmb();
        /* Only send ICC_DISABLE when Linux was actually active (avoid filling global
         * icc_localbuf[8] if s5netd was never running on a non-NET base). */
        if (was_linux_ready != 0u)
            net_icc_kick(S5_NET_ICC_DISABLE);
#ifndef S5_HOST_TEST
        /* Always wait (bounded) for CPU3 s5netd to finish teardown and clear linux_ready
         * before cutting MT6630 power rail or allowing a subsequent enable() to zero SHM! */
        if (was_linux_ready != 0u) {
            uint32_t max_steps = s_net.fast_shutdown ? 25u : (s_net.mt6630_hw_on ? 150u : 25u);
            for (uint32_t w = 0u; w < max_steps; ++w) {
                net_dmb();
                if (hdr->linux_ready == 0u) break;
                (void)s5_fw_rtos_dly_tsk(20u);
            }
        }
        /* CRITICAL (Issue #76): NEVER cut MT6630 power rail if CPU3 still reports linux_ready != 0!
         * Cutting power mid-SDIO/WMT teardown leaves CPU3 Linux stuck in D-state blocking power-off. */
        net_dmb();
        if (hdr->linux_ready == 0u) {
            net_mt6630_hw_power_off();
        } else {
            /* If MT6630 was only mid-async-ramp (mt6630_hw_on==0), neither BT_CTRL(1) nor
             * WIFI_CTRL(AP) was pushed to CPU3 yet, so cancelling the ramp is safe; otherwise
             * keep mt6630_hw_on intact so CPU3 teardown never hangs in SDIO/WMT D-state. */
            s5_mutex_lock(&s_net.pwr_lock);
            if (!s_net.mt6630_hw_on && s_net.mt6630_pwr_stage != 0u && s_net.mt6630_sync_waiters == 0u) {
                net_mt6630_hw_power_off_locked();
            } else {
                S5_LOG("[net] skip MT6630 power-off (CPU3 busy)\n");
            }
            s5_mutex_unlock(&s_net.pwr_lock);
        }
#else
        net_mt6630_hw_power_off();
#endif
        s_net.fast_shutdown = 0u;
        S5_LOG("[net] disabled (0-overhead)\n");
    }
    s5_mutex_unlock(&s_net.en_lock);
    return S5_NET_OK;
}

void s5_net_prepare_shutdown(void) {
    s_net.fast_shutdown = 1u;
}

void s5_net_shutdown(void) {
    s_net.enable_refcnt = 0u;
    s_net.fast_shutdown = 1u;
    if (s_net.enabled) (void)s5_net_set_enabled(0);
    s_net.fast_shutdown = 0u;
}

/* Strictly pure-RAM non-blocking teardown for dram_sleep (0x0644F9BE):
 * ZERO dly_tsk(), ZERO ICC kick, ZERO PMIC SPI IPC (CPU3 & PMIC teardown already ran in
 * core_pre_power_off_flush() while RTOS/Linux were live). */
void s5_net_shutdown_poweroff(void) {
    s_net.enable_refcnt = 0u;
    s_net.enabled       = 0u;
    s_net.fast_shutdown = 0u;
    net_dmb();
    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        s_net.listeners[i].used      = 0u;
        s_net.listeners[i].on_accept = 0;
        s_net.listeners[i].on_event  = 0;
        s_net.listeners[i].ctx       = 0;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        s_net.conns[i].used     = 0u;
        s_net.conns[i].on_event = 0;
        s_net.conns[i].ctx      = 0;
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
        s_net.udps[i].used     = 0u;
        s_net.udps[i].on_event = 0;
        s_net.udps[i].ctx      = 0;
    }
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
        s_net.bt_listeners[i].used       = 0u;
        s_net.bt_listeners[i].owner_slot = -1;
        s_net.bt_listeners[i].on_event   = 0;
        s_net.bt_listeners[i].ctx        = 0;
    }
    s_net.zc_rx_retained_mask = 0u;
    s_net.last_linux_ready    = 0u;
    s_net.bt_refcnt           = 0u;
    s_net.mt6630_pwr_stage    = 0u;
    s_net.bt_async_pending    = 0u;
    s_net.stale_obs_active    = 0u;
    uint8_t *bp = (uint8_t *)&s_net.bt_status;
    for (uint32_t i = 0u; i < sizeof(s_net.bt_status); ++i) bp[i] = 0u;
    volatile uint8_t *shm = net_shm_base();
    if (shm) {
        S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
        if (hdr->magic == S5_NET_SHM_MAGIC) {
            hdr->rtos_enabled = 0u;
            net_dmb();
        }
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

int s5_net_tcp_listen(uint16_t port, s5_net_accept_cb on_accept, s5_net_event_cb on_event, void *ctx) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (port == 0u || !on_event) return S5_NET_ERR_INVAL;

    int32_t slot = -1;
    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        if (!s_net.listeners[i].used) { slot = (int32_t)i; break; }
    }
    if (slot < 0) return S5_NET_ERR_FULL;

    s_net.listeners[slot].used      = 1u;
    s_net.listeners[slot].port      = port;
    s_net.listeners[slot].on_accept = on_accept;
    s_net.listeners[slot].on_event  = on_event;
    s_net.listeners[slot].ctx       = ctx;

    S5NetListenReq req;
    req.port    = port;
    req.backlog = 16u;
    int rc = net_tx_push(S5_NET_MSG_LISTEN_REQ, slot, &req, (uint16_t)sizeof(req));
    if (rc != S5_NET_OK) {
        s_net.listeners[slot].used = 0u;
        return rc;
    }
    return slot;
}

int s5_net_tcp_unlisten(int32_t listener_id) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (listener_id < 0 || (uint32_t)listener_id >= S5_NET_MAX_LISTENERS || !s_net.listeners[listener_id].used)
        return S5_NET_ERR_NOT_FOUND;
    s5_net_event_cb ev_cb = s_net.listeners[listener_id].on_event;
    void *ev_ctx = s_net.listeners[listener_id].ctx;
    s_net.listeners[listener_id].used = 0u;
    s_net.listeners[listener_id].on_accept = 0;
    s_net.listeners[listener_id].on_event = 0;
    s_net.listeners[listener_id].ctx = 0;
    /* Clear callbacks on already-closed inbound slots owned by this listener */
    for (uint32_t i = 0u; i < S5_NET_INBOUND_MAX; ++i) {
        if (!s_net.conns[i].used && s_net.conns[i].on_event == ev_cb && s_net.conns[i].ctx == ev_ctx) {
            s_net.conns[i].on_event = 0;
            s_net.conns[i].ctx = 0;
        }
    }
    return net_tx_push(S5_NET_MSG_LISTEN_CLOSE, listener_id, 0, 0u);
}

int s5_net_tcp_connect(uint32_t ipv4_be, uint16_t port, s5_net_event_cb on_event, void *ctx) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (port == 0u || !on_event) return S5_NET_ERR_INVAL;

    int32_t cid = -1;
    /* Outbound RTOS connects own slots S5_NET_OUTBOUND_BASE..S5_NET_MAX_CONNS-1 */
    for (uint32_t i = S5_NET_OUTBOUND_BASE; i < S5_NET_MAX_CONNS; ++i) {
        if (!s_net.conns[i].used) { cid = (int32_t)i; break; }
    }
    if (cid < 0) return S5_NET_ERR_FULL;

    s_net.conns[cid].used     = 1u;
    s_net.conns[cid].on_event = on_event;
    s_net.conns[cid].ctx      = ctx;

    S5NetConnectReq req;
    req.ipv4_be  = ipv4_be;
    req.port     = port;
    req.reserved = 0u;
    int rc = net_tx_push(S5_NET_MSG_CONNECT_REQ, cid, &req, (uint16_t)sizeof(req));
    if (rc != S5_NET_OK) {
        s_net.conns[cid].used = 0u;
        return rc;
    }
    return cid;
}

int s5_net_tcp_send(int32_t conn_id, const void *data, uint32_t len) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (conn_id < 0 || (uint32_t)conn_id >= S5_NET_MAX_CONNS || !s_net.conns[conn_id].used)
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
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (conn_id < 0 || (uint32_t)conn_id >= S5_NET_MAX_CONNS || !s_net.conns[conn_id].used)
        return S5_NET_ERR_NOT_FOUND;
    s_net.conns[conn_id].used = 0u;
    return net_tx_push(S5_NET_MSG_CLOSE_CONN, conn_id, 0, 0u);
}

int s5_net_udp_open(uint16_t local_port, uint32_t flags, s5_net_udp_cb on_event, void *ctx) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (!on_event) return S5_NET_ERR_INVAL;

    int32_t uid = -1;
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
        if (!s_net.udps[i].used) { uid = (int32_t)i; break; }
    }
    if (uid < 0) return S5_NET_ERR_FULL;

    s_net.udps[uid].used       = 1u;
    s_net.udps[uid].bound_port = local_port;
    s_net.udps[uid].on_event   = on_event;
    s_net.udps[uid].ctx        = ctx;

    S5NetUdpOpenReq req;
    req.local_port = local_port;
    req.flags      = (uint16_t)(flags & 0xFFFFu);
    int rc = net_tx_push(S5_NET_MSG_UDP_OPEN, uid, &req, (uint16_t)sizeof(req));
    if (rc != S5_NET_OK) {
        s_net.udps[uid].used = 0u;
        return rc;
    }
    return uid;
}

int s5_net_udp_sendto(int32_t udp_id, uint32_t peer_ipv4_be, uint16_t peer_port,
                      const void *data, uint32_t len) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (udp_id < 0 || (uint32_t)udp_id >= S5_NET_MAX_UDP || !s_net.udps[udp_id].used)
        return S5_NET_ERR_NOT_FOUND;
    if (peer_port == 0u || len > S5_NET_MAX_UDP_PAYLOAD || (!data && len > 0u))
        return S5_NET_ERR_INVAL;

    S5NetUdpDgramHdr dh;
    dh.peer_ipv4_be = peer_ipv4_be;
    dh.peer_port    = peer_port;
    dh.flags        = 0u;
    int rc = net_tx_push2(S5_NET_MSG_UDP_SEND, udp_id, &dh, (uint16_t)sizeof(dh), data, (uint16_t)len);
    return (rc == S5_NET_OK) ? (int)len : rc;
}

int s5_net_udp_close(int32_t udp_id) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (udp_id < 0 || (uint32_t)udp_id >= S5_NET_MAX_UDP || !s_net.udps[udp_id].used)
        return S5_NET_ERR_NOT_FOUND;
    s_net.udps[udp_id].used       = 0u;
    s_net.udps[udp_id].bound_port = 0u;
    return net_tx_push(S5_NET_MSG_UDP_CLOSE, udp_id, 0, 0u);
}

uint16_t s5_net_udp_get_port(int32_t udp_id) {
    if (!s_net.enabled || udp_id < 0 || (uint32_t)udp_id >= S5_NET_MAX_UDP || !s_net.udps[udp_id].used)
        return 0u;
    return s_net.udps[udp_id].bound_port;
}

int s5_net_wifi_ctrl(const S5NetWifiCtrlReq *req) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (!req || req->mode > S5_NET_WIFI_MODE_AP) return S5_NET_ERR_INVAL;
    if (req->mode == S5_NET_WIFI_MODE_AP) {
#ifndef S5_HOST_TEST
        /* Do not trample active stock Panasonic Wi-Fi/BT if stock netmw already holds MT6630 */
        if (!s_net.mt6630_hw_on && *(const volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK != 0u)
            return S5_NET_ERR_BUSY;
#endif
        int prc = net_mt6630_hw_power_on();
        if (prc != S5_NET_OK) return prc;
    }
    return net_tx_push(S5_NET_MSG_WIFI_CTRL, 0, req, (uint16_t)sizeof(*req));
}

static int net_phys_range_allowed(uint32_t pa, uint32_t len) {
    if (len == 0u || len > S5_NET_SEND_PHYS_MAX_LEN) return 0;
    if ((pa & 31u) != 0u) return 0;
    uint32_t end = pa + len;
    if (end <= pa) return 0; /* 32-bit wrap */
    /* 1. PB3 heap fallback cave (strictly after s5_net 384K SHM @ 0x87A00000..0x87A5FFFF) */
    if (pa >= 0x87A60000u && end <= 0x87EE7000u) return 1;
    /* 2. Bank-0 RTOS data / OSD / s5_heap / LiveView DRAM (strictly after 09_postboot5/21_osddata) */
    if (pa >= 0x88A67000u && end <= 0xC0000000u) return 1;
    /* 3. Bank-1 High DRAM (dram_alloc >= 0x40000000 -> phys 0xC0000000..0xFFFE0000) */
    if (pa >= 0xC0000000u && end <= 0xFFFE0000u) return 1;
    return 0;
}

int s5_net_send_phys(int32_t handle, const S5NetSendPhysDesc *desc) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (!desc || desc->len == 0u || desc->len > S5_NET_SEND_PHYS_MAX_LEN) return S5_NET_ERR_INVAL;
    if ((desc->phys_addr & 31u) != 0u) return S5_NET_ERR_INVAL;
    if (desc->proto == S5_NET_ZC_PROTO_TCP) {
        if (handle < 0 || (uint32_t)handle >= S5_NET_MAX_CONNS || !s_net.conns[handle].used)
            return S5_NET_ERR_NOT_FOUND;
    } else if (desc->proto == S5_NET_ZC_PROTO_UDP) {
        if (handle < 0 || (uint32_t)handle >= S5_NET_MAX_UDP || !s_net.udps[handle].used)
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
    if (!net_phys_range_allowed(bus_pa, desc->len)) return S5_NET_ERR_INVAL;

#ifndef S5_HOST_TEST
    /* Flush RTOS L1/L2 D-Cache ONLY for cached Low-VA Bank-0 DRAM (raw_addr < 0x40000000)!
     * Per L1 MMU table, VA 0x40000000..0x6FFFFFFF is Non-shareable Device MMIO (NEVER DCCMVAC!),
     * and Bank-1 DRAM (0xC0000000..0xFFFFFFFF) is mapped Normal Non-Cacheable (no flush needed). */
    if (raw_addr < 0x40000000u)
        s5_dcache_clean(raw_addr, desc->len);
#endif
    S5NetSendPhysDesc out = *desc;
    out.phys_addr = bus_pa;
    net_dmb();
    return net_tx_push(S5_NET_MSG_SEND_PHYS, handle, &out, (uint16_t)sizeof(out));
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
    if (conn_id < 0 || (uint32_t)conn_id >= S5_NET_MAX_CONNS || !s_net.conns[conn_id].used)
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

int s5_net_zc_rx_retain(const void *buf) {
    if (!s_net.enabled || !buf) return S5_NET_ERR_INVAL;
    uintptr_t p    = (uintptr_t)buf;
    uintptr_t base = (uintptr_t)net_zc_rx_ptr(0u);
    if (p < base) return S5_NET_ERR_INVAL;
    uintptr_t diff = p - base;
    if ((diff & (S5_NET_ZC_SLOT_SIZE - 1u)) != 0u) return S5_NET_ERR_INVAL;
    uint32_t sid = (uint32_t)(diff / S5_NET_ZC_SLOT_SIZE);
    if (sid >= S5_NET_ZC_RX_SLOTS) return S5_NET_ERR_INVAL;
    volatile uint8_t *shm = net_shm_base();
    if (!shm) return S5_NET_ERR_IO;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    if (hdr->zc_rx_owner[sid] != S5_NET_ZC_INFLIGHT) return S5_NET_ERR_INVAL;
    s_net.zc_rx_retained_mask |= (1ULL << sid);
    return (int)sid;
}

void s5_net_zc_rx_release(int32_t slot_id) {
    if (!s_net.enabled || slot_id < 0 || (uint32_t)slot_id >= S5_NET_ZC_RX_SLOTS) return;
    volatile uint8_t *shm = net_shm_base();
    if (!shm) return;
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    net_dmb();
    if (hdr->zc_rx_owner[slot_id] != S5_NET_ZC_INFLIGHT) return;
    s_net.zc_rx_retained_mask &= ~(1ULL << (uint32_t)slot_id);
#ifndef S5_HOST_TEST
    s5_dcache_clean_inv((uint32_t)(uintptr_t)net_zc_rx_ptr((uint32_t)slot_id), S5_NET_ZC_SLOT_SIZE);
#endif
    net_dmb();
    hdr->zc_rx_owner[slot_id] = S5_NET_ZC_FREE;
    net_dmb();
}

/* ========================= FIRST-CLASS BLUETOOTH API ===================== */

static void bt_dispatch_event(uint32_t ev_type, const void *data, uint32_t len) {
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
        if (s_net.bt_listeners[i].used && s_net.bt_listeners[i].on_event) {
            s_net.bt_listeners[i].on_event(s_net.bt_listeners[i].ctx, ev_type, data, len);
        }
    }
}

int s5_bt_set_enabled(int enable, uint32_t flags) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (enable) {
        s5_mutex_lock(&s_net.pwr_lock);
#ifndef S5_HOST_TEST
        if (!s_net.mt6630_hw_on && *(const volatile uint32_t *)(uintptr_t)S5_VA_NETMW_PWR_REFMASK != 0u) {
            s5_mutex_unlock(&s_net.pwr_lock);
            return S5_NET_ERR_BUSY;
        }
#endif
        if (s_net.bt_refcnt > 0u) {
            if (s_net.bt_refcnt < 255u) s_net.bt_refcnt++;
            int need_sync = (!(flags & S5_BT_FLAG_ASYNC_PWR) && s_net.bt_async_pending) ? 1 : 0;
            s5_mutex_unlock(&s_net.pwr_lock);
            if (need_sync) {
                int prc = net_mt6630_hw_power_on();
                if (prc != S5_NET_OK) {
                    s5_mutex_lock(&s_net.pwr_lock);
                    if (s_net.bt_refcnt > 0u) s_net.bt_refcnt--;
                    s5_mutex_unlock(&s_net.pwr_lock);
                    return prc;
                }
            }
            return S5_NET_OK;
        }
        if ((flags & S5_BT_FLAG_FORCE_WMT) != 0u) {
#ifndef S5_HOST_TEST
            if ((flags & S5_BT_FLAG_ASYNC_PWR) != 0u && !s_net.mt6630_hw_on) {
                if (s_net.mt6630_pwr_stage == 0u) {
                    (void)s5_fw_pmic_gpio_set(0x00010000u, 1u);
                    (void)s5_fw_wlan_pwr_rail(1u);
                    s_net.mt6630_pwr_stage = 1u;
                    s_net.mt6630_pwr_ts_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
                }
                s_net.bt_async_pending  = 1u;
                s_net.bt_async_flags    = (uint8_t)(flags & S5_BT_FLAG_FORCE_WMT);
                s_net.bt_refcnt         = 1u;
                s_net.bt_status.enabled = 0u; /* Set to 1 once stage 2 pushes BT_CTRL(1) */
                s5_mutex_unlock(&s_net.pwr_lock);
                return S5_NET_OK;
            }
#endif
            s5_mutex_unlock(&s_net.pwr_lock);
            int prc = net_mt6630_hw_power_on();
            if (prc != S5_NET_OK) return prc;
        } else {
            s5_mutex_unlock(&s_net.pwr_lock);
        }
        S5BtCtrlReq req;
        req.enable   = 1u;
        req.flags    = (uint8_t)(flags & S5_BT_FLAG_FORCE_WMT);
        req.reserved = 0u;
        int rc = net_tx_push(S5_NET_MSG_BT_CTRL, 0, &req, (uint16_t)sizeof(req));
        if (rc == S5_NET_OK) {
            s5_mutex_lock(&s_net.pwr_lock);
            s_net.bt_refcnt = 1u;
            s_net.bt_status.enabled = 1u;
            s5_mutex_unlock(&s_net.pwr_lock);
        }
        return rc;
    } else {
        s5_mutex_lock(&s_net.pwr_lock);
        if (s_net.bt_refcnt > 1u) {
            s_net.bt_refcnt--;
            s5_mutex_unlock(&s_net.pwr_lock);
            return S5_NET_OK;
        }
        s_net.bt_refcnt = 0u;
        if (s_net.bt_async_pending) {
            /* Async power-on never pushed BT_CTRL(1) to Linux yet -> cancel cleanly without
             * ever cutting the power rail out from under an in-flight sync Wi-Fi AP ramp! */
            s_net.bt_async_pending      = 0u;
            s_net.bt_status.enabled     = 0u;
            s_net.bt_status.ready       = 0u;
            s_net.bt_status.scanning    = 0u;
            s_net.bt_status.advertising = 0u;
            if (!s_net.mt6630_hw_on && s_net.mt6630_pwr_stage != 0u && s_net.mt6630_sync_waiters == 0u)
                net_mt6630_hw_power_off_locked();
            s5_mutex_unlock(&s_net.pwr_lock);
            return S5_NET_OK;
        }
        s5_mutex_unlock(&s_net.pwr_lock);
        S5BtCtrlReq req;
        req.enable   = 0u;
        req.flags    = (uint8_t)(flags & 0xFFu);
        req.reserved = 0u;
        int rc = net_tx_push(S5_NET_MSG_BT_CTRL, 0, &req, (uint16_t)sizeof(req));
        if (rc == S5_NET_OK) {
            s_net.bt_status.enabled     = 0u;
            s_net.bt_status.ready       = 0u;
            s_net.bt_status.scanning    = 0u;
            s_net.bt_status.advertising = 0u;
        }
        return rc;
    }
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
    /* Wait briefly for any in-flight s5_net_poll() on uiTSK before detaching callbacks */
    for (uint32_t w = 0u; s_net.poll_busy && w < 500u; w += 2u)
        s5_yield_ms(2u);

    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
        if (s_net.listeners[i].used &&
            (net_cb_owned_by((const void *)s_net.listeners[i].on_event, owner_slot) ||
             net_cb_owned_by((const void *)s_net.listeners[i].on_accept, owner_slot))) {
            (void)s5_net_tcp_unlisten((int32_t)i);
        }
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
        if (net_cb_owned_by((const void *)s_net.conns[i].on_event, owner_slot)) {
            if (s_net.conns[i].used && s_net.enabled)
                (void)s5_net_tcp_close((int32_t)i);
            s_net.conns[i].used     = 0u;
            s_net.conns[i].on_event = 0;
            s_net.conns[i].ctx      = 0;
        }
    }
    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
        if (net_cb_owned_by((const void *)s_net.udps[i].on_event, owner_slot)) {
            if (s_net.udps[i].used && s_net.enabled)
                (void)s5_net_udp_close((int32_t)i);
            s_net.udps[i].used     = 0u;
            s_net.udps[i].on_event = 0;
            s_net.udps[i].ctx      = 0;
        }
    }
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
    net_dmb();
    for (uint32_t w = 0u; s_net.poll_busy && w < 500u; w += 2u)
        s5_yield_ms(2u);
}

int s5_bt_register_cb(s5_bt_event_cb on_event, void *ctx) {
    if (!on_event) return S5_NET_ERR_INVAL;
    int32_t owner = s5_plugin_find_owner_by_pc((uintptr_t)on_event & ~(uintptr_t)1u);
    if (owner < 0)
        owner = s5_plugin_find_owner_by_pc((uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1u);
    for (uint32_t i = 0u; i < S5_BT_MAX_LISTENERS; ++i) {
        if (!s_net.bt_listeners[i].used) {
            s_net.bt_listeners[i].used       = 1u;
            s_net.bt_listeners[i].owner_slot = (int8_t)owner;
            s_net.bt_listeners[i].on_event   = on_event;
            s_net.bt_listeners[i].ctx        = ctx;
            return (int)i;
        }
    }
    return S5_NET_ERR_FULL;
}

int s5_bt_unregister_cb(int32_t handle) {
    if (handle < 0 || (uint32_t)handle >= S5_BT_MAX_LISTENERS || !s_net.bt_listeners[handle].used)
        return S5_NET_ERR_NOT_FOUND;
    s_net.bt_listeners[handle].used       = 0u;
    s_net.bt_listeners[handle].owner_slot = -1;
    s_net.bt_listeners[handle].on_event   = 0;
    s_net.bt_listeners[handle].ctx        = 0;
    return S5_NET_OK;
}

int s5_bt_hci_send(const uint8_t *h4_pkt, uint32_t len) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (!h4_pkt || len == 0u || len > S5_BT_MAX_HCI_PKT) return S5_NET_ERR_INVAL;
    return net_tx_push(S5_NET_MSG_BT_HCI_TX, 0, h4_pkt, (uint16_t)len);
}

int s5_bt_scan_start(uint8_t active, uint16_t interval_ms, uint16_t window_ms, uint8_t mode) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    S5BtScanCfg cfg;
    cfg.enable      = 1u;
    cfg.active      = active ? 1u : 0u;
    cfg.mode        = mode;
    cfg.filter_dup  = 0u;
    cfg.interval_ms = interval_ms ? interval_ms : 60u;
    cfg.window_ms   = window_ms ? window_ms : 30u;
    return net_tx_push(S5_NET_MSG_BT_SCAN_CFG, 0, &cfg, (uint16_t)sizeof(cfg));
}

int s5_bt_scan_stop(void) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    S5BtScanCfg cfg;
    uint8_t *p = (uint8_t *)&cfg;
    for (uint32_t i = 0u; i < sizeof(cfg); ++i) p[i] = 0u;
    return net_tx_push(S5_NET_MSG_BT_SCAN_CFG, 0, &cfg, (uint16_t)sizeof(cfg));
}

int s5_bt_adv_start(const char *name, const uint8_t *mfg_data, uint8_t mfg_len, uint16_t interval_ms) {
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
    return s5_bt_adv_raw(0u, interval_ms ? interval_ms : 200u, ad, pos, 0, 0u);
}

int s5_bt_adv_raw(uint8_t connectable, uint16_t interval_ms,
                  const uint8_t *adv_data, uint8_t adv_len,
                  const uint8_t *scan_rsp, uint8_t scan_rsp_len) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    if (adv_len > 31u || scan_rsp_len > 31u) return S5_NET_ERR_INVAL;
    if ((adv_len > 0u && !adv_data) || (scan_rsp_len > 0u && !scan_rsp)) return S5_NET_ERR_INVAL;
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
    return net_tx_push(S5_NET_MSG_BT_ADV_RAW, 0, &cfg, (uint16_t)sizeof(cfg));
}

int s5_bt_adv_stop(void) {
    if (!s_net.enabled) return S5_NET_ERR_DISABLED;
    S5BtAdvRawCfg cfg;
    uint8_t *p = (uint8_t *)&cfg;
    for (uint32_t i = 0u; i < sizeof(cfg); ++i) p[i] = 0u;
    return net_tx_push(S5_NET_MSG_BT_ADV_RAW, 0, &cfg, (uint16_t)sizeof(cfg));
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

    /* Advance non-blocking MT6630 power-on state machine (0 ms dly_tsk on uiTSK!) */
    net_mt6630_poll_async();

    /* Cold-boot resilience (Issue #68/#76) + plain DEVKIT_BASE auto-fuse:
     * Cap S5_NET_ICC_ENABLE retries strictly to S5_NET_ENABLE_RETRY_MAX (2 retries @ ~1s = 3 total
     * packets << 8-slot global icc_localbuf). If CPU3 s5netd still hasn't responded after retries
     * + 1 grace interval (and real uptime >= 10s), trip no_daemon fuse cleanly to 0-overhead OFF! */
    if (hdr->linux_ready == 0u) {
        s_net.last_linux_ready = 0u;
        if (++s_net.enable_retry_ticks >= S5_NET_ENABLE_RETRY_TICKS) {
            s_net.enable_retry_ticks = 0u;
            if (s_net.enable_retry_count < S5_NET_ENABLE_RETRY_MAX) {
                s_net.enable_retry_count++;
                net_icc_kick(S5_NET_ICC_ENABLE);
            } else {
                int should_trip = 1;
#ifndef S5_HOST_TEST
                uint32_t t_now = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
                /* Require real live clock >= 10s so slow NET cold-boot & -M none QEMU never false-trip */
                if (t_now < 10000u) should_trip = 0;
#endif
                if (should_trip && s5_mutex_trylock_bounded(&s_net.en_lock, 0u)) {
                    s_net.no_daemon = 1u;
                    s_net.enabled = 0u;
                    s_net.enable_refcnt = 0u;
                    s_net.last_linux_ready = 0u;
                    hdr->rtos_enabled = 0u;
                    net_dmb();
                    /* Non-blocking trylock on uiTSK so no_daemon fuse never stalls behind sync ramp */
                    if (s5_mutex_trylock_bounded(&s_net.pwr_lock, 0u)) {
                        s_net.bt_refcnt = 0u;
                        net_mt6630_hw_power_off_locked();
                        s5_mutex_unlock(&s_net.pwr_lock);
                    } else {
                        s_net.bt_refcnt = 0u;
                        s_net.bt_async_pending = 0u;
                    }
                    s_net.bt_status.enabled = 0u;
                    s_net.bt_status.ready = 0u;
                    s_net.bt_status.advertising = 0u;
                    s_net.bt_status.scanning = 0u;
                    s_net.bt_status.last_err = S5_BT_ERR_NO_DAEMON;
                    S5_LOG("[net] auto-disabled: CPU3 s5netd absent (requires DEVKIT_NET)\n");
                    /* Notify active listeners/conns & BT callbacks before clearing slots */
                    for (uint32_t i = 0u; i < S5_NET_MAX_LISTENERS; ++i) {
                        if (s_net.listeners[i].used) {
                            s5_net_event_cb cb = s_net.listeners[i].on_event;
                            void *ctx = s_net.listeners[i].ctx;
                            s_net.listeners[i].used = 0u;
                            s_net.listeners[i].on_accept = 0;
                            s_net.listeners[i].on_event = 0;
                            s_net.listeners[i].ctx = 0;
                            if (cb) cb(ctx, (int32_t)i, S5_NET_EV_CLOSED, 0, 0u);
                        }
                    }
                    for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
                        if (s_net.conns[i].used) {
                            s5_net_event_cb cb = s_net.conns[i].on_event;
                            void *ctx = s_net.conns[i].ctx;
                            s_net.conns[i].used = 0u;
                            s_net.conns[i].on_event = 0;
                            s_net.conns[i].ctx = 0;
                            if (cb) cb(ctx, (int32_t)i, S5_NET_EV_CLOSED, 0, 0u);
                        }
                    }
                    for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
                        s_net.udps[i].used = 0u;
                        s_net.udps[i].on_event = 0;
                        s_net.udps[i].ctx = 0;
                    }
                    s5_mutex_unlock(&s_net.en_lock);
                    bt_dispatch_event(S5_BT_EV_STATUS, &s_net.bt_status, (uint32_t)sizeof(s_net.bt_status));
                    s5_ui_toast("CORE.net.need_base", 2600u);
                    __sync_lock_release(&s_net.poll_busy);
                    return 0;
                }
            }
        }
    } else {
        s_net.no_daemon = 0u;
        s_net.enable_retry_ticks = 0u;
        s_net.enable_retry_count = 0u;
        if (s_net.last_linux_ready == 0u) {
            s_net.last_linux_ready = 1u;
            net_dmb();
            /* Kick once if setup frames (listen/BT/AP) were queued while linux_ready was 0 */
            if (hdr->tx_head != hdr->tx_tail)
                net_icc_kick(S5_NET_ICC_KICK);
        }
    }

    uint8_t *rx_tmp = (uint8_t *)(void *)(shm + S5_NET_RTOS_SCRATCH_OFF);

    int processed = 0;
    S5NetFrameHdr fh;
    while (processed < 32 && s_net.enabled && net_rx_pop(&fh, rx_tmp)) {
        processed++;
        if (fh.type == S5_NET_MSG_LISTEN_ACK) {
            int32_t lid = fh.handle;
            int32_t rc = 0;
            if (fh.len >= 4u) {
                const uint8_t *s = rx_tmp;
                uint8_t *d = (uint8_t *)&rc;
                for (uint32_t i = 0u; i < 4u; ++i) d[i] = s[i];
            }
            if (rc != 0 && lid >= 0 && (uint32_t)lid < S5_NET_MAX_LISTENERS && s_net.listeners[lid].used) {
                s5_net_event_cb cb = s_net.listeners[lid].on_event;
                void *ctx = s_net.listeners[lid].ctx;
                s_net.listeners[lid].used = 0u;
                s_net.listeners[lid].on_accept = 0;
                s_net.listeners[lid].on_event = 0;
                s_net.listeners[lid].ctx = 0;
                if (cb) cb(ctx, lid, S5_NET_EV_CLOSED, 0, 0u);
            }
        } else if (fh.type == S5_NET_MSG_ACCEPT_EV && fh.len >= sizeof(S5NetAcceptEv)) {
            S5NetAcceptEv ev;
            const uint8_t *s = rx_tmp;
            uint8_t *d = (uint8_t *)&ev;
            for (uint32_t i = 0u; i < sizeof(ev); ++i) d[i] = s[i];

            int32_t cid = fh.handle;
            int32_t lid = ev.listener_id;
            if (cid >= 0 && (uint32_t)cid < S5_NET_INBOUND_MAX &&
                lid >= 0 && (uint32_t)lid < S5_NET_MAX_LISTENERS &&
                s_net.listeners[lid].used) {
                /* If a prior conn on this inbound slot hadn't received CLOSED yet, close it cleanly first */
                if (s_net.conns[cid].used && s_net.conns[cid].on_event) {
                    s5_net_event_cb prev_cb = s_net.conns[cid].on_event;
                    void *prev_ctx = s_net.conns[cid].ctx;
                    s_net.conns[cid].used = 0u;
                    prev_cb(prev_ctx, cid, S5_NET_EV_CLOSED, 0, 0u);
                }
                s_net.conns[cid].used     = 1u;
                s_net.conns[cid].on_event = s_net.listeners[lid].on_event;
                s_net.conns[cid].ctx      = s_net.listeners[lid].ctx;
                if (s_net.listeners[lid].on_accept) {
                    s_net.listeners[lid].on_accept(s_net.listeners[lid].ctx, lid, cid,
                                                   ev.peer_ipv4_be, ev.peer_port);
                }
            } else if (cid >= 0 && (uint32_t)cid < S5_NET_INBOUND_MAX) {
                /* Listener already closed: tell Linux to close the orphaned inbound socket */
                (void)net_tx_push(S5_NET_MSG_CLOSE_CONN, cid, 0, 0u);
            }
        } else if (fh.type == S5_NET_MSG_CONNECT_ACK) {
            int32_t cid = fh.handle;
            if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS && s_net.conns[cid].used) {
                int32_t rc = 0;
                if (fh.len >= 4u) {
                    const uint8_t *s = rx_tmp;
                    uint8_t *d = (uint8_t *)&rc;
                    for (uint32_t i = 0u; i < 4u; ++i) d[i] = s[i];
                }
                s5_net_event_cb cb = s_net.conns[cid].on_event;
                void *ctx = s_net.conns[cid].ctx;
                if (rc == 0) {
                    if (cb) cb(ctx, cid, S5_NET_EV_CONNECTED, 0, 0u);
                } else {
                    s_net.conns[cid].used = 0u;
                    if (cb) cb(ctx, cid, S5_NET_EV_CLOSED, 0, 0u);
                }
            }
        } else if (fh.type == S5_NET_MSG_RECV_DATA) {
            int32_t cid = fh.handle;
            if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS && s_net.conns[cid].used) {
                if (s_net.conns[cid].on_event)
                    s_net.conns[cid].on_event(s_net.conns[cid].ctx, cid, S5_NET_EV_DATA,
                                              rx_tmp, fh.len);
            }
        } else if (fh.type == S5_NET_MSG_CONN_CLOSED) {
            int32_t cid = fh.handle;
            if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS && s_net.conns[cid].used) {
                s5_net_event_cb cb = s_net.conns[cid].on_event;
                void *ctx = s_net.conns[cid].ctx;
                s_net.conns[cid].used = 0u;
                if (cb) cb(ctx, cid, S5_NET_EV_CLOSED, 0, 0u);
            }
        } else if (fh.type == S5_NET_MSG_UDP_ACK) {
            int32_t uid = fh.handle;
            if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP && s_net.udps[uid].used) {
                int32_t rc = 0;
                uint16_t bport = s_net.udps[uid].bound_port;
                if (fh.len >= sizeof(S5NetUdpAck)) {
                    S5NetUdpAck ack;
                    const uint8_t *s = rx_tmp;
                    uint8_t *d = (uint8_t *)&ack;
                    for (uint32_t i = 0u; i < sizeof(ack); ++i) d[i] = s[i];
                    rc    = ack.rc;
                    bport = ack.bound_port;
                } else if (fh.len >= 4u) {
                    const uint8_t *s = rx_tmp;
                    uint8_t *d = (uint8_t *)&rc;
                    for (uint32_t i = 0u; i < 4u; ++i) d[i] = s[i];
                }
                if (rc != 0) {
                    s5_net_udp_cb cb = s_net.udps[uid].on_event;
                    void *ctx = s_net.udps[uid].ctx;
                    s_net.udps[uid].used = 0u;
                    s_net.udps[uid].bound_port = 0u;
                    if (cb) cb(ctx, uid, S5_NET_EV_CLOSED, 0u, 0u, 0, 0u);
                } else {
                    s_net.udps[uid].bound_port = bport;
                }
            }
        } else if (fh.type == S5_NET_MSG_SEND_PHYS_DONE && fh.len >= sizeof(S5NetSendPhysDone)) {
            S5NetSendPhysDone done;
            const uint8_t *s = rx_tmp;
            uint8_t *d = (uint8_t *)&done;
            for (uint32_t i = 0u; i < sizeof(done); ++i) d[i] = s[i];
            int32_t h = fh.handle;
            if (done.proto == S5_NET_ZC_PROTO_TCP) {
                /* Deliver PHYS_DONE even if the conn closed mid-DMA so owner can safely release buffer */
                if (h >= 0 && (uint32_t)h < S5_NET_MAX_CONNS && s_net.conns[h].on_event) {
                    s_net.conns[h].on_event(s_net.conns[h].ctx, h, S5_NET_EV_PHYS_DONE,
                                            (const uint8_t *)&done, (uint32_t)sizeof(done));
                }
            } else if (done.proto == S5_NET_ZC_PROTO_UDP) {
                if (h >= 0 && (uint32_t)h < S5_NET_MAX_UDP && s_net.udps[h].on_event) {
                    s_net.udps[h].on_event(s_net.udps[h].ctx, h, S5_NET_EV_PHYS_DONE,
                                           0u, 0u, (const uint8_t *)&done, (uint32_t)sizeof(done));
                }
            }
        } else if (fh.type == S5_NET_MSG_UDP_RECV && fh.len >= sizeof(S5NetUdpDgramHdr)) {
            int32_t uid = fh.handle;
            if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP && s_net.udps[uid].used) {
                S5NetUdpDgramHdr dh;
                const uint8_t *s = rx_tmp;
                uint8_t *d = (uint8_t *)&dh;
                for (uint32_t i = 0u; i < sizeof(dh); ++i) d[i] = s[i];
                if (s_net.udps[uid].on_event) {
                    s_net.udps[uid].on_event(s_net.udps[uid].ctx, uid, S5_NET_EV_UDP_RECV,
                                             dh.peer_ipv4_be, dh.peer_port,
                                             rx_tmp + sizeof(dh),
                                             (uint32_t)fh.len - (uint32_t)sizeof(dh));
                }
            }
        } else if (fh.type == S5_NET_MSG_ZC_RX && fh.len >= sizeof(S5NetZcDesc)) {
            S5NetZcDesc desc;
            const uint8_t *s = rx_tmp;
            uint8_t *d = (uint8_t *)&desc;
            for (uint32_t i = 0u; i < sizeof(desc); ++i) d[i] = s[i];
            if (desc.slot_id < S5_NET_ZC_RX_SLOTS && desc.len <= S5_NET_ZC_SLOT_SIZE) {
                uint8_t *buf = net_zc_rx_ptr(desc.slot_id);
#ifndef S5_HOST_TEST
                if (desc.len > 0u)
                    s5_dcache_inval((uint32_t)(uintptr_t)buf, desc.len);
#endif
                s_net.zc_rx_retained_mask &= ~(1ULL << desc.slot_id);
                if (desc.proto == S5_NET_ZC_PROTO_TCP) {
                    int32_t cid = fh.handle;
                    if (cid >= 0 && (uint32_t)cid < S5_NET_MAX_CONNS &&
                        s_net.conns[cid].used && s_net.conns[cid].on_event) {
                        s_net.conns[cid].on_event(s_net.conns[cid].ctx, cid,
                                                  S5_NET_EV_DATA, buf, desc.len);
                    }
                } else if (desc.proto == S5_NET_ZC_PROTO_UDP) {
                    int32_t uid = fh.handle;
                    if (uid >= 0 && (uint32_t)uid < S5_NET_MAX_UDP &&
                        s_net.udps[uid].used && s_net.udps[uid].on_event) {
                        s_net.udps[uid].on_event(s_net.udps[uid].ctx, uid, S5_NET_EV_UDP_RECV,
                                                 desc.peer_ipv4_be, desc.peer_port,
                                                 buf, desc.len);
                    }
                }
                if ((s_net.zc_rx_retained_mask & (1ULL << desc.slot_id)) == 0ULL) {
                    s5_net_zc_rx_release((int32_t)desc.slot_id);
                }
            }
        } else if (fh.type == S5_NET_MSG_BT_STATUS && fh.len >= sizeof(S5BtStatus)) {
            uint8_t *d = (uint8_t *)&s_net.bt_status;
            for (uint32_t i = 0u; i < sizeof(S5BtStatus); ++i) d[i] = rx_tmp[i];
            bt_dispatch_event(S5_BT_EV_STATUS, &s_net.bt_status, (uint32_t)sizeof(S5BtStatus));
        } else if (fh.type == S5_NET_MSG_BT_ADV_EV && fh.len >= sizeof(S5BtAdvReport)) {
            bt_dispatch_event(S5_BT_EV_ADV_REPORT, rx_tmp, (uint32_t)sizeof(S5BtAdvReport));
        } else if (fh.type == S5_NET_MSG_BT_HCI_RX && fh.len > 0u) {
            bt_dispatch_event(S5_BT_EV_HCI_RX, rx_tmp, (uint32_t)fh.len);
        }
    }
    /* Deliver periodic tick ONLY to currently active TCP/UDP sockets (0 overhead when idle;
     * drives KCP ikcp_update() timers on UDP sockets automatically!) */
    if (s_net.enabled) {
        for (uint32_t i = 0u; i < S5_NET_MAX_CONNS; ++i) {
            if (s_net.conns[i].used && s_net.conns[i].on_event) {
                s_net.conns[i].on_event(s_net.conns[i].ctx, (int32_t)i, S5_NET_EV_TICK, 0, 0u);
            }
        }
        for (uint32_t i = 0u; i < S5_NET_MAX_UDP; ++i) {
            if (s_net.udps[i].used && s_net.udps[i].on_event) {
                s_net.udps[i].on_event(s_net.udps[i].ctx, (int32_t)i, S5_NET_EV_TICK, 0u, 0u, 0, 0u);
            }
        }
    }
    __sync_lock_release(&s_net.poll_busy);
    return processed;
}
