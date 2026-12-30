#ifndef S5_SSH_BENCH_H
#define S5_SSH_BENCH_H

/* ============================================================================
 * Luminol Wi-Fi Throughput Benchmark Server (TCP :2224, netssh.s5p)
 *
 * Moved out of Core s5_wifi_ui.c (~1.7 KiB saved from 256 KiB S5_DK.BIN).
 * Preserves 100% wire compatibility with tools/wifi_bench.py:
 *   - Request  (12 B LE): SshBenchReq  { magic="S5BM", mode, flags, rsv, total_bytes }
 *   - Response (16 B LE): SshBenchResp { magic="S5BR", bytes_done, elapsed_ms, zc_pkts }
 *   - Fast path TX: double-buffered Plan B SEND_PHYS (2x 256 KiB on s5_heap),
 *     with automatic fallback to Plan A ZC TX when SEND_PHYS is unavailable.
 *   - RX sink & PING echo over Plan A ZC RX / ring TCP.
 *   - Lock order: s_ctrl_lock -> s_srv_lock -> s_bench_lock.
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "s5_ssh_proto.h"

#define S5_SSH_BENCH_PORT       2224u
#define S5_SSH_BENCH_REQ_MAGIC  0x4D423553u /* "S5BM" */
#define S5_SSH_BENCH_RSP_MAGIC  0x52423553u /* "S5BR" */

#define S5_SSH_BENCH_MODE_RX    1u /* PC -> Camera Upload sink */
#define S5_SSH_BENCH_MODE_TX    2u /* Camera -> PC Download blast */
#define S5_SSH_BENCH_MODE_PING  3u /* RTT echo probe */

#define S5_SSH_BENCH_MAX_B      (256u * 1024u * 1024u)
#define S5_SSH_BENCH_PHYS_SZ    (256u * 1024u)
#define S5_SSH_BENCH_PHYS_SLOTS 2u

typedef struct {
    uint32_t magic;       /* S5_SSH_BENCH_REQ_MAGIC */
    uint8_t  mode;        /* S5_SSH_BENCH_MODE_* */
    uint8_t  flags;       /* reserved, 0 */
    uint16_t reserved;
    uint32_t total_bytes; /* Bytes to transfer (0..256 MiB) */
} SshBenchReq;

typedef struct {
    uint32_t magic;       /* S5_SSH_BENCH_RSP_MAGIC */
    uint32_t bytes_done;
    uint32_t elapsed_ms;
    uint32_t zc_pkts;
} SshBenchResp;

typedef struct {
    const S5CoreApi *api;
    uint8_t  enabled;
    uint8_t  mode;
    uint8_t  hdr_got;
    uint8_t  tx_done;
    int32_t  lid;
    int32_t  cid;
    uint8_t  hdr_buf[sizeof(SshBenchReq)];
    uint32_t target_bytes;
    uint32_t cur_bytes;
    uint32_t queued_bytes;
    uint32_t t0_ms;
    uint32_t last_rx_kibs;
    uint32_t last_tx_kibs;
    uint32_t last_bytes;
    uint32_t ping_cnt;
    uint32_t zc_pkts;
    uint8_t  phys_inflight; /* Bitmask: bit 0=slot0, bit 1=slot1 */
    uint8_t  phys_disabled; /* Per-conn fallback latch after permanent SEND_PHYS error */
    uint8_t  pad[2];
    uint32_t conn_gen;
    uint32_t phys_tok_seq;
    uint32_t phys_tok[S5_SSH_BENCH_PHYS_SLOTS];
    uint32_t phys_len[S5_SSH_BENCH_PHYS_SLOTS];
    uint32_t phys_gen[S5_SSH_BENCH_PHYS_SLOTS];
    void    *phys_buf[S5_SSH_BENCH_PHYS_SLOTS];
} SshBenchState;

static SshBenchState     s_bench;
static volatile uint32_t s_bench_lock = 0u; /* Lock order: s_ctrl_lock -> s_srv_lock -> s_bench_lock */

static inline uint32_t ssh_bench_u32_le(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline void ssh_bench_put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t ssh_bench_calc_kibs(uint32_t bytes, uint32_t elapsed_ms) {
    if (bytes == 0u) return 0u;
    if (elapsed_ms == 0u) elapsed_ms = 1u;
    if (bytes < 4000000u && elapsed_ms < 4000000u)
        return (bytes * 1000u) / (elapsed_ms * 1024u);
    return ((bytes >> 10) * 1000u) / elapsed_ms;
}

static void ssh_bench_lock(const S5CoreApi *api) {
    uint32_t spins = 0u;
    while (__sync_lock_test_and_set(&s_bench_lock, 1u) != 0u) {
        if (++spins >= 64u) {
            spins = 0u;
            if (api && api->yield_ms) api->yield_ms(1u);
        } else {
#ifndef S5_HOST_TEST
            __asm__ volatile("yield" ::: "memory");
#endif
        }
    }
    sshc_dmb();
}

static void ssh_bench_unlock(void) {
    sshc_dmb();
    __sync_lock_release(&s_bench_lock);
}

static void ssh_bench_free_phys_if_idle_locked(const S5CoreApi *api) {
    if (!api || !api->heap_free) return;
    for (uint32_t s = 0u; s < S5_SSH_BENCH_PHYS_SLOTS; ++s) {
        if ((s_bench.phys_inflight & (uint8_t)(1u << s)) == 0u && s_bench.phys_buf[s]) {
            api->heap_free(s_bench.phys_buf[s]);
            s_bench.phys_buf[s] = 0;
        }
    }
}

static void ssh_bench_reset_conn_locked(const S5CoreApi *api) {
    s_bench.cid           = -1;
    s_bench.mode          = 0u;
    s_bench.hdr_got       = 0u;
    s_bench.tx_done       = 0u;
    s_bench.phys_disabled = 0u;
    s_bench.conn_gen++;
    if (s_bench.conn_gen == 0u) s_bench.conn_gen = 1u;
    s_bench.target_bytes  = 0u;
    s_bench.cur_bytes     = 0u;
    s_bench.queued_bytes  = 0u;
    s_bench.t0_ms         = 0u;
    s_bench.zc_pkts       = 0u;
    ssh_bench_free_phys_if_idle_locked(api);
}

static void ssh_bench_send_rx_result_locked(const S5CoreApi *api, int32_t cid) {
    uint32_t dt = sshc_tick_ms() - s_bench.t0_ms;
    if (dt == 0u) dt = 1u;
    s_bench.last_rx_kibs = ssh_bench_calc_kibs(s_bench.cur_bytes, dt);
    s_bench.last_bytes   = s_bench.cur_bytes;

    uint8_t rsp[16];
    ssh_bench_put_u32_le(rsp + 0,  S5_SSH_BENCH_RSP_MAGIC);
    ssh_bench_put_u32_le(rsp + 4,  s_bench.cur_bytes);
    ssh_bench_put_u32_le(rsp + 8,  dt);
    ssh_bench_put_u32_le(rsp + 12, s_bench.zc_pkts);
    if (api && api->net_tcp_send)
        (void)api->net_tcp_send(cid, rsp, (uint32_t)sizeof(rsp));
}

static void ssh_bench_finish_tx_locked(const S5CoreApi *api, int32_t cid) {
    uint32_t dt = sshc_tick_ms() - s_bench.t0_ms;
    if (dt == 0u) dt = 1u;
    s_bench.tx_done      = 1u;
    s_bench.last_tx_kibs = ssh_bench_calc_kibs(s_bench.cur_bytes, dt);
    s_bench.last_bytes   = s_bench.cur_bytes;
    if (api && api->net_tcp_close)
        (void)api->net_tcp_close(cid);
    ssh_bench_reset_conn_locked(api);
}

static void ssh_bench_pump_tx_locked(const S5CoreApi *api, int32_t cid) {
    if (!api || s_bench.mode != S5_SSH_BENCH_MODE_TX || s_bench.tx_done)
        return;
    if (s_bench.target_bytes == 0u) {
        ssh_bench_finish_tx_locked(api, cid);
        return;
    }

#ifndef S5_HOST_TEST
    /* Fast path: double-buffered Plan B SEND_PHYS (2x 256 KiB Bank-0 Cached via /proc/s5_dma) */
    if (!s_bench.phys_disabled && api->net_send_phys && api->heap_alloc &&
        s_bench.queued_bytes == 0u && s_bench.cur_bytes == 0u) {
        for (uint32_t s = 0u; s < S5_SSH_BENCH_PHYS_SLOTS; ++s) {
            if (!s_bench.phys_buf[s]) {
                uint8_t *buf = (uint8_t *)api->heap_alloc(S5_SSH_BENCH_PHYS_SZ, 64u);
                if (buf) {
                    /* Scrub heap contents so previously freed DRAM never leaks over plaintext :2224 */
                    ssh_memset(buf, 0x55u, S5_SSH_BENCH_PHYS_SZ);
                    buf[0] = 0x53u;
                    buf[S5_SSH_BENCH_PHYS_SZ - 1u] = 0x35u;
                    s_bench.phys_buf[s] = buf;
                }
            }
        }
    }
    if (!s_bench.phys_disabled && api->net_send_phys && (s_bench.phys_buf[0] || s_bench.phys_buf[1])) {
        for (uint32_t s = 0u; s < S5_SSH_BENCH_PHYS_SLOTS; ++s) {
            if (!s_bench.phys_buf[s]) continue;
            if ((s_bench.phys_inflight & (uint8_t)(1u << s)) != 0u) continue;
            if (s_bench.queued_bytes >= s_bench.target_bytes) break;
            uint32_t rem = s_bench.target_bytes - s_bench.queued_bytes;
            uint32_t chunk = (rem > S5_SSH_BENCH_PHYS_SZ) ? S5_SSH_BENCH_PHYS_SZ : rem;
            uint32_t tok = ++s_bench.phys_tok_seq;
            if (tok == 0u) tok = ++s_bench.phys_tok_seq;
            S5NetSendPhysDesc pd;
            ssh_memset(&pd, 0u, (uint32_t)sizeof(pd));
            pd.phys_addr = (uint32_t)(uintptr_t)s_bench.phys_buf[s];
            pd.len       = chunk;
            pd.token     = tok;
            pd.proto     = S5_NET_ZC_PROTO_TCP;
            int prc = api->net_send_phys(cid, &pd);
            if (prc == S5_NET_OK) {
                s_bench.phys_tok[s] = tok;
                s_bench.phys_len[s] = chunk;
                s_bench.phys_gen[s] = s_bench.conn_gen;
                s_bench.phys_inflight |= (uint8_t)(1u << s);
                s_bench.queued_bytes += chunk;
            } else if (prc == S5_NET_ERR_FULL) {
                break;
            } else {
                if (s_bench.phys_inflight == 0u && s_bench.queued_bytes == 0u) {
                    /* Latch fallback to Plan A ZC TX for this conn so EV_TICK won't churn 512 KiB */
                    s_bench.phys_disabled = 1u;
                    ssh_bench_free_phys_if_idle_locked(api);
                    goto plan_a_tx;
                }
                break;
            }
        }
        return;
    }
plan_a_tx:
#endif

    if (!api->net_zc_tx_alloc || !api->net_zc_tx_send_tcp || !api->net_zc_tx_free)
        return;
    for (uint32_t burst = 0u; burst < 32u && s_bench.cur_bytes < s_bench.target_bytes; ++burst) {
        uint32_t rem = s_bench.target_bytes - s_bench.cur_bytes;
        uint32_t chunk = (rem > S5_NET_ZC_SLOT_SIZE) ? S5_NET_ZC_SLOT_SIZE : rem;
        int32_t slot = -1;
        uint8_t *dst = (uint8_t *)api->net_zc_tx_alloc(&slot);
        if (!dst || slot < 0) break;
        dst[0] = 0x53u;
        dst[chunk - 1u] = 0x35u;
        int rc = api->net_zc_tx_send_tcp(slot, cid, chunk);
        if (rc < 0) {
            api->net_zc_tx_free(slot);
            break;
        }
        s_bench.cur_bytes += chunk;
        s_bench.zc_pkts++;
    }
    uint32_t dt = sshc_tick_ms() - s_bench.t0_ms;
    if (dt >= 50u && s_bench.cur_bytes > 0u) {
        s_bench.last_tx_kibs = ssh_bench_calc_kibs(s_bench.cur_bytes, dt);
        s_bench.last_bytes   = s_bench.cur_bytes;
    }
    if (s_bench.cur_bytes >= s_bench.target_bytes)
        ssh_bench_finish_tx_locked(api, cid);
}

static void ssh_bench_on_accept(void *ctx, int32_t lid, int32_t cid, uint32_t ip, uint16_t port) {
    (void)lid; (void)ip; (void)port;
    const S5CoreApi *api = ctx ? (const S5CoreApi *)ctx : s_bench.api;
    if (!sshc_rt_try_ref()) {
        if (api && api->net_tcp_close)
            (void)api->net_tcp_close(cid);
        return;
    }
    ssh_bench_lock(api);
    int32_t old_cid = (s_bench.cid >= 0 && s_bench.cid != cid) ? s_bench.cid : -1;
    ssh_bench_reset_conn_locked(api);
    s_bench.cid = cid;
    ssh_bench_unlock();
    if (old_cid >= 0 && api && api->net_tcp_close)
        (void)api->net_tcp_close(old_cid);
    sshc_rt_unref();
}

static void ssh_bench_on_event(void *ctx, int32_t cid, uint32_t ev, const uint8_t *data, uint32_t len) {
    const S5CoreApi *api = ctx ? (const S5CoreApi *)ctx : s_bench.api;
    if (!api) return;

    /* Always process Plan B SEND_PHYS_DONE even if s_rt is already NULL (e.g. another plugin
     * keeps s5_net alive while Debug SSH toggled OFF) so 2x 256 KiB DMA slabs never leak or hang. */
    if (ev == S5_NET_EV_PHYS_DONE) {
        if (!data || len < (uint32_t)sizeof(S5NetSendPhysDone)) return;
        uint32_t done_tok = ssh_bench_u32_le(data + 0);
        int32_t  done_res = (int32_t)ssh_bench_u32_le(data + 4);
        ssh_bench_lock(api);
        int match_s = -1;
        for (uint32_t s = 0u; s < S5_SSH_BENCH_PHYS_SLOTS; ++s) {
            if ((s_bench.phys_inflight & (uint8_t)(1u << s)) != 0u &&
                done_tok == s_bench.phys_tok[s]) {
                match_s = (int)s;
                break;
            }
        }
        if (match_s >= 0) {
            uint32_t submitted = s_bench.phys_len[match_s];
            uint32_t sub_gen   = s_bench.phys_gen[match_s];
            s_bench.phys_inflight &= (uint8_t)~(1u << (uint32_t)match_s);
            s_bench.phys_tok[match_s] = 0u;
            s_bench.phys_len[match_s] = 0u;
            s_bench.phys_gen[match_s] = 0u;
            if (cid == s_bench.cid && sub_gen == s_bench.conn_gen &&
                s_bench.mode == S5_SSH_BENCH_MODE_TX && !s_bench.tx_done) {
                if (done_res > 0 && (uint32_t)done_res == submitted) {
                    s_bench.cur_bytes += (uint32_t)done_res;
                    s_bench.zc_pkts++;
                    uint32_t dt = sshc_tick_ms() - s_bench.t0_ms;
                    if (dt >= 50u) {
                        s_bench.last_tx_kibs = ssh_bench_calc_kibs(s_bench.cur_bytes, dt);
                        s_bench.last_bytes   = s_bench.cur_bytes;
                    }
                    if (s_bench.cur_bytes >= s_bench.target_bytes && s_bench.phys_inflight == 0u)
                        ssh_bench_finish_tx_locked(api, cid);
                    else
                        ssh_bench_pump_tx_locked(api, cid);
                } else {
                    if (api->net_tcp_close)
                        (void)api->net_tcp_close(cid);
                    ssh_bench_reset_conn_locked(api);
                }
            } else {
                ssh_bench_free_phys_if_idle_locked(api);
            }
        }
        ssh_bench_unlock();
        return;
    }

    if (!sshc_rt_try_ref()) return;
    ssh_bench_lock(api);

    if (cid != s_bench.cid) {
        ssh_bench_unlock();
        sshc_rt_unref();
        return;
    }

    if (ev == S5_NET_EV_DATA && data && len > 0u) {
        uint32_t off = 0u;
        if (s_bench.mode == 0u) {
            while (off < len && s_bench.hdr_got < (uint8_t)sizeof(SshBenchReq))
                s_bench.hdr_buf[s_bench.hdr_got++] = data[off++];
            if (s_bench.hdr_got < (uint8_t)sizeof(SshBenchReq)) {
                ssh_bench_unlock();
                sshc_rt_unref();
                return;
            }
            uint32_t magic       = ssh_bench_u32_le(s_bench.hdr_buf + 0);
            uint8_t  mode        = s_bench.hdr_buf[4];
            uint32_t total_bytes = ssh_bench_u32_le(s_bench.hdr_buf + 8);
            if (magic != S5_SSH_BENCH_REQ_MAGIC ||
                mode < S5_SSH_BENCH_MODE_RX || mode > S5_SSH_BENCH_MODE_PING) {
                if (api && api->net_tcp_close)
                    (void)api->net_tcp_close(cid);
                ssh_bench_reset_conn_locked(api);
                ssh_bench_unlock();
                sshc_rt_unref();
                return;
            }
            s_bench.mode         = mode;
            s_bench.target_bytes = (total_bytes > S5_SSH_BENCH_MAX_B)
                                   ? S5_SSH_BENCH_MAX_B : total_bytes;
            s_bench.cur_bytes    = 0u;
            s_bench.queued_bytes = 0u;
            s_bench.t0_ms        = sshc_tick_ms();
            s_bench.zc_pkts      = 0u;
            if (mode == S5_SSH_BENCH_MODE_TX) {
                ssh_bench_pump_tx_locked(api, cid);
                ssh_bench_unlock();
                sshc_rt_unref();
                return;
            }
        }
        uint32_t rem = len - off;
        if (rem > 0u) {
            if (s_bench.mode == S5_SSH_BENCH_MODE_RX) {
                s_bench.cur_bytes += rem;
                s_bench.zc_pkts++;
                uint32_t dt = sshc_tick_ms() - s_bench.t0_ms;
                if (dt >= 100u) {
                    s_bench.last_rx_kibs = ssh_bench_calc_kibs(s_bench.cur_bytes, dt);
                    s_bench.last_bytes   = s_bench.cur_bytes;
                }
                if (s_bench.target_bytes > 0u && s_bench.cur_bytes >= s_bench.target_bytes) {
                    ssh_bench_send_rx_result_locked(api, cid);
                    s_bench.mode    = 0u;
                    s_bench.hdr_got = 0u;
                }
            } else if (s_bench.mode == S5_SSH_BENCH_MODE_PING) {
                s_bench.ping_cnt++;
                if (api && api->net_tcp_send)
                    (void)api->net_tcp_send(cid, data + off, rem);
            }
        }
    } else if (ev == S5_NET_EV_TICK) {
        if (s_bench.mode == S5_SSH_BENCH_MODE_TX)
            ssh_bench_pump_tx_locked(api, cid);
    } else if (ev == S5_NET_EV_CLOSED) {
        if (s_bench.mode == S5_SSH_BENCH_MODE_RX && s_bench.cur_bytes > 0u) {
            uint32_t dt = sshc_tick_ms() - s_bench.t0_ms;
            if (dt == 0u) dt = 1u;
            s_bench.last_rx_kibs = ssh_bench_calc_kibs(s_bench.cur_bytes, dt);
            s_bench.last_bytes   = s_bench.cur_bytes;
        }
        ssh_bench_reset_conn_locked(api);
    }
    ssh_bench_unlock();
    sshc_rt_unref();
}

static void s5_ssh_bench_init(void) {
    ssh_memset(&s_bench, 0u, (uint32_t)sizeof(s_bench));
    s_bench.lid  = -1;
    s_bench.cid  = -1;
    s_bench_lock = 0u;
}

static int s5_ssh_bench_set_enabled(const S5CoreApi *api, int enable) {
    if (!api) return S5_NET_ERR_INVAL;
    if (enable) {
        if (!api->net_is_enabled || !api->net_is_enabled() || !api->net_tcp_listen)
            return S5_NET_ERR_DISABLED;
        ssh_bench_lock(api);
        int already = (s_bench.enabled && s_bench.lid >= 0) ? 1 : 0;
        s_bench.api = api;
        ssh_bench_unlock();
        if (already) return S5_NET_OK;

        /* net_is_auth_exempt_name("netssh.s5p") exempts :2224 automatically */
        int32_t lid = api->net_tcp_listen(S5_SSH_BENCH_PORT,
                                          ssh_bench_on_accept, ssh_bench_on_event,
                                          (void *)api);
        if (lid < 0) return lid;

        int dup = 0;
        ssh_bench_lock(api);
        if (s_bench.enabled && s_bench.lid >= 0) {
            dup = 1;
        } else {
            s_bench.api = api;
            __atomic_store_n(&s_bench.lid, lid, __ATOMIC_RELEASE);
            __atomic_store_n(&s_bench.enabled, 1u, __ATOMIC_RELEASE);
            ssh_bench_reset_conn_locked(api);
        }
        ssh_bench_unlock();
        if (dup && api->net_tcp_unlisten)
            (void)api->net_tcp_unlisten(lid);
        return S5_NET_OK;
    }

    ssh_bench_lock(api);
    int32_t lid = s_bench.lid;
    int32_t cid = s_bench.cid;
    __atomic_store_n(&s_bench.enabled, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_bench.lid, -1, __ATOMIC_RELEASE);
    ssh_bench_reset_conn_locked(api);
    ssh_bench_unlock();

    /* Unlisten BEFORE closing cid so conns[cid].on_event stays alive for trailing EV_PHYS_DONE */
    if (lid >= 0 && api->net_tcp_unlisten)
        (void)api->net_tcp_unlisten(lid);
    if (cid >= 0 && api->net_tcp_close)
        (void)api->net_tcp_close(cid);
    return S5_NET_OK;
}

static int s5_ssh_bench_is_enabled(void) {
    return (__atomic_load_n(&s_bench.enabled, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&s_bench.lid, __ATOMIC_ACQUIRE) >= 0) ? 1 : 0;
}

/* Called AFTER net_set_enabled(0) once CPU3 s5netd is stopped -> safe to reclaim remaining DMA slabs */
static void s5_ssh_bench_reclaim_phys(const S5CoreApi *api) {
    if (!api) return;
    ssh_bench_lock(api);
    s_bench.phys_inflight = 0u;
    for (uint32_t s = 0u; s < S5_SSH_BENCH_PHYS_SLOTS; ++s) {
        s_bench.phys_tok[s] = 0u;
        s_bench.phys_len[s] = 0u;
        s_bench.phys_gen[s] = 0u;
    }
    ssh_bench_free_phys_if_idle_locked(api);
    ssh_bench_unlock();
}

/* Called from sshc_teardown_active() BEFORE nulling s_rt so trailing EV_PHYS_DONE drains safely.
 * Note: caller holds s_ctrl_lock; no s5_net_poll() callback acquires s_ctrl_lock (trylock in timer). */
static void s5_ssh_bench_stop(const S5CoreApi *api) {
    if (!api) return;
    (void)s5_ssh_bench_set_enabled(api, 0);
    if (!api->net_is_enabled || !api->net_is_enabled()) {
        s5_ssh_bench_reclaim_phys(api);
        return;
    }
    for (uint32_t waited = 0u; waited < 200u; waited += 2u) {
        ssh_bench_lock(api);
        uint8_t infl = s_bench.phys_inflight;
        ssh_bench_unlock();
        if (infl == 0u) break;
        if (!api->net_is_enabled()) {
            s5_ssh_bench_reclaim_phys(api);
            return;
        }
        if (api->net_poll) (void)api->net_poll();
        if (api->yield_ms) api->yield_ms(2u);
    }
}

/* Pure-RAM dram_sleep teardown: zero locks, zero sleep, zero heap_free */
static void s5_ssh_bench_poweroff(void) {
    s_bench.enabled = 0u;
    s_bench.lid     = -1;
    s_bench.cid     = -1;
}

#endif /* S5_SSH_BENCH_H */
