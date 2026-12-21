#ifndef S5_LAB_HTTP_H
#define S5_LAB_HTTP_H

/* ============================================================================
 * s5_lab_http.h — LUMIX Lab v3.1.0 Route C HTTPS REST Server (TCP Port 443)
 *
 * Runs directly on top of Luminol's s5_net TCP bridge + s5_lab_tls.h (TLS 1.2
 * ECDHE-ECDSA-CHACHA20-POLY1305 with SAN IP:192.168.54.1).
 *
 * All connection + Plan B DMA + thumbnail LRU buffers (~3.4 MiB) are dynamically allocated via
 * api->heap_alloc ONLY when Route C Wi-Fi is active and freed on teardown ->
 * 0 B DRAM overhead when OFF, minimal .bss in lumixlab.s5p.
 *
 * Implemented Official LUMIX Lab v3.1.0 Endpoints:
 *   - POST /auth
 *   - POST /media/gallery/current-sd
 *   - POST /media/gallery/count
 *   - POST /media/gallery/info
 *   - POST /media/gallery/thumbnail
 *   - POST /media/image              (full + 16 MiB Range streaming, 0 timeout!)
 *   - POST /media/transfer/count, /media/transfer/info, /media/transfer/notify
 *   - POST /lut/info, /lut/send-prepare, /lut/send, /lut/abort-send,
 *          /lut/delete, /lut/rename, /lut/rearrange, /lut/set-display-setting,
 *          /lut/file
 *   - POST /remote/get-state
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "s5_lab_tls.h"
#include "s5_lab_gallery.h"
#include "s5_lab_lut.h"

#define LAB_HTTP_PORT           443u
/* Strictly < S5_NET_INBOUND_MAX (8) so s5netd always has >=1 free inbound slot to
 * accept an overflow client and deliver ACCEPT_EV (allowing our LRU eviction to run)
 * while still leaving >=1 slot for netssh coexistence. */
#define LAB_HTTP_MAX_CONNS      6u
#define LAB_HTTP_RX_CAP         4608u
#define LAB_HTTP_RESP_CAP       65536u
#define LAB_HTTP_THUMB_SCRATCH  131072u
#define LAB_HTTP_LUT_CHUNK      3072u
#define LAB_HTTP_FILE_CHUNK     3584u   /* Fallback ring chunk: +21B TLS = 3605B <= 4096B IPC */
#define LAB_HTTP_PUMP_BURST     16u     /* Max fallback TLS records pumped per tick (full thumb in 1 tick!) */
#define LAB_HTTP_TCACHE_SLOTS   32u     /* Hot thumbnail LRU cache (~512 KiB in DRAM heap while AP ON) */
#define LAB_HTTP_TCACHE_MAX     16384u  /* Max cached thumbnail size (16 KiB covers ~99% EXIF IFD1 thumbs) */
#define LAB_HTTP_SD_READ_CAP    262144u  /* 256 KiB single aligned SD sequential read */
#define LAB_HTTP_DMA_BUF_CAP    1056768u /* 1032 KiB >= HTTP hdr + 64 x (16 KiB + 21 B TLS) */

#define LAB_HTTP_TX_IDLE        0u
#define LAB_HTTP_TX_BUF         1u      /* Streaming from slot resp_buf */
#define LAB_HTTP_TX_FILE        2u      /* Fallback: streaming via 4 KiB SHM ring */
#define LAB_HTTP_TX_PHYS        3u      /* Fast path: double-buffered Plan B SEND_PHYS DMA */

typedef struct {
    uint8_t    active;
    uint8_t    tx_mode;
    uint8_t    fd_open;
    uint8_t    in_parse;
    uint8_t    close_after_tx;
    uint8_t    pad_slot[3];
    int32_t    conn_id;
    uint32_t   last_active_ms;

    LabTlsConn tls;

    /* Decrypted HTTP request accumulation buffer */
    uint8_t    rx[LAB_HTTP_RX_CAP];
    uint32_t   rx_len;

    /* Streaming response state */
    uint32_t   tx_off;        /* For TX_BUF: offset in resp_buf; for TX_FILE: staged len/off */
    uint32_t   tx_len;
    uint32_t   fd;
    uint32_t   file_rem;      /* Remaining SD bytes to read */
    uint8_t    stage[LAB_HTTP_FILE_CHUNK];
    uint32_t   stage_len;     /* Unsent staged plaintext (retry on -3 backpressure) */
    uint8_t    resp_buf[LAB_HTTP_RESP_CAP];
} LabHttpSlot;

typedef struct {
    uint32_t   obj_id;
    uint32_t   jpg_size;
    uint32_t   raw_size;
    uint32_t   scan_gen;
    uint32_t   last_use;
    uint16_t   len;
    uint8_t    slot_idx;
    uint8_t    type;
    uint8_t    valid;
    uint8_t    pad_tc[3];
    uint8_t    data[LAB_HTTP_TCACHE_MAX];
} LabThumbCacheEntry;

typedef struct {
    const S5CoreApi *api;
    LabGalState     *gal;
    LabLutState     *lut;
    void           (*state_lock)(void);
    void           (*state_unlock)(void);

    int32_t          listener_id;
    uint8_t          running;
    uint8_t          lut_rx_active;
    int8_t           lut_rx_slot;     /* Slot index owning active HTTP LUT upload, or -1 */
    int8_t           dma_owner;       /* -1 = free, 0..7 = slot owning Plan B DMA pool */
    uint8_t          dma_inflight;    /* 1 while CPU3 s5netd is transmitting dma_active_idx */
    uint8_t          dma_active_idx;  /* 0 or 1: buffer currently owned by CPU3 DMA */
    uint8_t          dma_fill_done[2];/* 1 once dma_buf[b] is ready to submit */
    uint8_t          auth_issued;     /* 1 after first /auth re-seeded token with Linux entropy */

    char             auth_token[20];  /* Per-boot 16-char random hex AuthToken */

    uint32_t         dma_len[2];      /* Pre-encrypted TLS bytes ready in dma_buf[0..1] */
    uint32_t         dma_token;       /* Monotonic completion token for S5_NET_EV_PHYS_DONE */
    uint32_t         dma_t0_ms;       /* Start SYSTIM_MS for throughput log */
    uint32_t         dma_submit_ms;   /* Submit timestamp for 15s DMA watchdog */
    uint32_t         dma_bytes;       /* Raw file bytes sent in current DMA transfer */

    uint32_t         lut_rx_total;
    uint32_t         lut_rx_got;
    uint32_t         req_count;
    uint32_t         rng_salt;
    uint32_t         tcache_tick;
    uint32_t         last_activity_ms; /* Last Wi-Fi HTTP/DMA activity for anti-sleep keep-awake */

    LabHttpSlot        slots[LAB_HTTP_MAX_CONNS];
    LabThumbCacheEntry tcache[LAB_HTTP_TCACHE_SLOTS];
    uint8_t            thumb_scratch[LAB_HTTP_THUMB_SCRATCH];
    uint8_t            sd_buf[LAB_HTTP_SD_READ_CAP] __attribute__((aligned(64)));
    uint8_t            dma_buf[2][LAB_HTTP_DMA_BUF_CAP] __attribute__((aligned(64)));
} LabHttpServer;

/* ========================= Compact String / JSON Helpers ================= */

static inline char lht_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static uint32_t lht_strlen(const char *s) {
    uint32_t n = 0u;
    while (s && s[n]) n++;
    return n;
}

static int lht_streq(const char *a, uint32_t alen, const char *lit) {
    uint32_t n = lht_strlen(lit);
    if (alen != n) return 0;
    for (uint32_t i = 0u; i < n; ++i)
        if (a[i] != lit[i]) return 0;
    return 1;
}

static int lht_hdr_eq_ci(const char *a, uint32_t alen, const char *lit) {
    uint32_t n = lht_strlen(lit);
    if (alen != n) return 0;
    for (uint32_t i = 0u; i < n; ++i)
        if (lht_lower(a[i]) != lht_lower(lit[i])) return 0;
    return 1;
}

static void lht_append(uint8_t *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (s && *s && *pos < cap) buf[(*pos)++] = (uint8_t)*s++;
}

static void lht_append_n(uint8_t *buf, uint32_t *pos, uint32_t cap, const char *s, uint32_t n) {
    for (uint32_t i = 0u; i < n && *pos < cap; ++i) buf[(*pos)++] = (uint8_t)s[i];
}

static void lht_append_json_esc(uint8_t *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (s && *s && *pos + 2u < cap) {
        char c = *s++;
        if (c == '"' || c == '\\') {
            buf[(*pos)++] = '\\';
            buf[(*pos)++] = (uint8_t)c;
        } else if ((uint8_t)c >= 0x20u && (uint8_t)c != 0x7Fu) {
            buf[(*pos)++] = (uint8_t)c;
        }
    }
}

static void lht_append_u32(uint8_t *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) { if (*pos < cap) buf[(*pos)++] = '0'; return; }
    while (v > 0u && n < sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0u && *pos < cap) buf[(*pos)++] = (uint8_t)tmp[--n];
}

static uint32_t lht_parse_u32(const char *p, const char *end, const char **out_next) {
    uint32_t v = 0u;
    int overflow = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        uint32_t d = (uint32_t)(*p - '0');
        if (v > (0xFFFFFFFFu - d) / 10u) overflow = 1;
        else v = v * 10u + d;
        p++;
    }
    if (out_next) *out_next = p;
    return overflow ? 0xFFFFFFFFu : v;
}

/* Minimal JSON field extractors (handles both string "123" and integer 123) */
static const char *lht_json_find(const char *json, uint32_t len, const char *key) {
    uint32_t klen = lht_strlen(key);
    if (!json || klen == 0u || len < klen + 3u) return 0;
    for (uint32_t i = 0u; i + klen + 2u < len; ++i) {
        if (json[i] != '"') continue;
        int match = 1;
        for (uint32_t j = 0u; j < klen; ++j) {
            if (json[i + 1u + j] != key[j]) { match = 0; break; }
        }
        if (!match || json[i + 1u + klen] != '"') continue;
        uint32_t p = i + 2u + klen;
        while (p < len && (json[p] == ' ' || json[p] == '\t' || json[p] == ':')) p++;
        if (p < len) return json + p;
    }
    return 0;
}

static int lht_json_get_u32(const char *json, uint32_t len, const char *key, uint32_t *out) {
    const char *v = lht_json_find(json, len, key);
    if (!v) return 0;
    const char *end = json + len;
    if (*v == '"') v++;
    if (v >= end || *v < '0' || *v > '9') return 0;
    *out = lht_parse_u32(v, end, 0);
    return 1;
}

static int lht_json_get_str(const char *json, uint32_t len, const char *key, char *out, uint32_t cap) {
    const char *v = lht_json_find(json, len, key);
    if (!v || cap == 0u) return 0;
    const char *end = json + len;
    if (*v != '"') return 0;
    v++;
    uint32_t n = 0u;
    while (v < end && *v != '"' && n + 1u < cap) {
        if (*v == '\\' && v + 1 < end) v++;
        out[n++] = *v++;
    }
    out[n] = '\0';
    return 1;
}

/* ========================= Raw TCP Transport Glue ======================== */

static int lht_raw_tx(void *ctx, int32_t conn_id, const void *data, uint32_t len) {
    LabHttpServer *h = (LabHttpServer *)ctx;
    if (!h || !h->api || !h->api->net_tcp_send) return -1;
    return h->api->net_tcp_send(conn_id, data, len);
}

static inline uint32_t lht_now_ms(void) {
#ifndef S5_HOST_TEST
    return *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
#else
    return 0u;
#endif
}

static void lht_close_slot(LabHttpServer *h, uint32_t idx, int call_tcp_close) {
    if (!h || idx >= LAB_HTTP_MAX_CONNS) return;
    LabHttpSlot *s = &h->slots[idx];
    if (!s->active) return;
    if (h->dma_owner == (int8_t)idx) {
        h->dma_owner        = -1;
        h->dma_len[0]       = 0u;
        h->dma_len[1]       = 0u;
        h->dma_fill_done[0] = 0u;
        h->dma_fill_done[1] = 0u;
        /* Keep dma_inflight intact until S5_NET_EV_PHYS_DONE arrives so CPU0
         * never overwrites dma_buf while CPU3 s5netd is still reading it! */
    }
    if (h->lut_rx_active && h->lut_rx_slot == (int8_t)idx) {
        lab_lut_cancel_upload(h->lut);
        h->lut_rx_active = 0u;
        h->lut_rx_slot   = -1;
    }
    if (s->fd_open && h->api && h->api->file_close) {
        h->api->file_close(s->fd);
        s->fd_open = 0u;
    }
    int32_t cid = s->conn_id;
    s->active  = 0u;
    s->tx_mode = LAB_HTTP_TX_IDLE;
    s->conn_id = -1;
    s->tls.state = LAB_TLS_ST_CLOSED;
    if (call_tcp_close && cid >= 0 && h->api && h->api->net_tcp_close)
        (void)h->api->net_tcp_close(cid);
}

static int lht_find_slot(const LabHttpServer *h, int32_t conn_id) {
    for (uint32_t i = 0u; i < LAB_HTTP_MAX_CONNS; ++i) {
        if (h->slots[i].active && h->slots[i].conn_id == conn_id) return (int)i;
    }
    return -1;
}

/* ========================= Plan B Zero-Copy DMA Pump ===================== */

/* Fill dma_buf[b] with optional HTTP response header + up to max_chunks x 256 KiB of 16 KiB
 * TLS 1.2 records. Passing max_chunks=1 during background overlap keeps uiTSK responsive!
 * Returns >0 bytes when buffer is ready/progressed, 0=EOF, -1=err. */
static int lht_dma_fill_chunks(LabHttpServer *h, uint32_t idx, uint32_t b, uint32_t max_chunks) {
    LabHttpSlot *s = &h->slots[idx];
    uint8_t *dst = h->dma_buf[b];
    uint32_t pos = h->dma_len[b];

    if (s->stage_len > 0u) {
        uint32_t enc = lab_tls_encrypt_rec_to(&s->tls, LAB_TLS_REC_APP, s->stage, s->stage_len, dst + pos);
        if (enc == 0u) return -1;
        pos += enc;
        s->stage_len = 0u;
    }

    uint32_t chunks = 0u;
    while (chunks < max_chunks && s->file_rem > 0u && s->fd_open &&
           pos + LAB_HTTP_SD_READ_CAP + 16u * 21u <= LAB_HTTP_DMA_BUF_CAP) {
        uint32_t want = (s->file_rem > LAB_HTTP_SD_READ_CAP) ? LAB_HTTP_SD_READ_CAP : s->file_rem;
        int32_t nr = (h->api && h->api->file_read) ? h->api->file_read(s->fd, h->sd_buf, want) : 0;
        if (nr <= 0) return -1;
        uint32_t got = (uint32_t)nr;
        uint32_t off = 0u;
        while (off < got) {
            uint32_t rec_pt = got - off;
            if (rec_pt > LAB_TLS_MAX_PT_DMA) rec_pt = LAB_TLS_MAX_PT_DMA;
            uint32_t enc = lab_tls_encrypt_rec_to(&s->tls, LAB_TLS_REC_APP, h->sd_buf + off, rec_pt, dst + pos);
            if (enc == 0u) return -1;
            pos += enc;
            off += rec_pt;
        }
        s->file_rem -= got;
        h->dma_bytes += got;
        chunks++;
        if (s->file_rem == 0u && s->fd_open && h->api && h->api->file_close) {
            h->api->file_close(s->fd);
            s->fd_open = 0u;
        }
    }

    h->dma_len[b] = pos;
    if (pos > 0u && (s->file_rem == 0u || !s->fd_open ||
                     pos + LAB_HTTP_SD_READ_CAP + 16u * 21u > LAB_HTTP_DMA_BUF_CAP)) {
        h->dma_fill_done[b] = 1u;
    }
    return (int)pos;
}

/* Submit pre-filled dma_buf[b] to CPU3 Linux via Plan B S5_NET_MSG_SEND_PHYS.
 * Returns 0=submitted, 1=ring full (retry next tick), -1=fatal error. */
static int lht_dma_submit(LabHttpServer *h, uint32_t idx, uint32_t b) {
    LabHttpSlot *s = &h->slots[idx];
    if (!h->api || !h->api->net_send_phys || h->dma_len[b] == 0u) return -1;
    S5NetSendPhysDesc d;
    ltls_memset(&d, 0u, (uint32_t)sizeof(d));
    d.phys_addr = (uint32_t)(uintptr_t)h->dma_buf[b];
    d.len       = h->dma_len[b];
    d.token     = ++h->dma_token;
    d.proto     = S5_NET_ZC_PROTO_TCP;
    int rc = h->api->net_send_phys(s->conn_id, &d);
    if (rc == 0) {
        h->dma_inflight     = 1u;
        h->dma_active_idx   = (uint8_t)b;
        h->dma_fill_done[b] = 0u;
        h->dma_submit_ms    = lht_now_ms();
        s->last_active_ms   = h->dma_submit_ms;
        return 0;
    }
    if (rc == S5_NET_ERR_FULL) return 1;
    return -1;
}

static void lht_dma_finish(LabHttpServer *h, uint32_t idx) {
    LabHttpSlot *s = &h->slots[idx];
    if (s->fd_open && h->api && h->api->file_close) {
        h->api->file_close(s->fd);
        s->fd_open = 0u;
    }
    if (S5_API_LOG_ENABLED(h->api) && h->api->log_str && h->dma_bytes > 0u) {
        uint32_t dt = lht_now_ms() - h->dma_t0_ms;
        if (dt == 0u) dt = 1u;
        uint32_t kb = h->dma_bytes >> 10;
        uint32_t kbps = (kb * 1000u) / dt;
        uint8_t buf[64];
        uint32_t p = 0u;
        lht_append(buf, &p, sizeof(buf) - 2u, "[DMA] ");
        lht_append_u32(buf, &p, sizeof(buf) - 2u, kb);
        lht_append(buf, &p, sizeof(buf) - 2u, "KB ");
        lht_append_u32(buf, &p, sizeof(buf) - 2u, dt);
        lht_append(buf, &p, sizeof(buf) - 2u, "ms ");
        lht_append_u32(buf, &p, sizeof(buf) - 2u, kbps);
        lht_append(buf, &p, sizeof(buf) - 2u, "KB/s\n");
        buf[p] = '\0';
        h->api->log_str((const char *)buf);
    }
    h->dma_owner        = -1;
    h->dma_len[0]       = 0u;
    h->dma_len[1]       = 0u;
    h->dma_fill_done[0] = 0u;
    h->dma_fill_done[1] = 0u;
    s->tx_mode          = LAB_HTTP_TX_IDLE;
    if (s->close_after_tx)
        lht_close_slot(h, idx, 1);
}

static void lht_try_parse_rx(LabHttpServer *h, uint32_t idx);

/* ========================= Streaming TX Pump ============================= */

static void lht_on_app_rx(void *ctx, int32_t slot_i, const uint8_t *pt, uint32_t len);
static void lht_log_kv(LabHttpServer *h, const char *tag, uint32_t v1, uint32_t v2, const char *s1);

static void lht_pump_slot(LabHttpServer *h, uint32_t idx) {
    LabHttpSlot *s = &h->slots[idx];
    if (!s->active) return;

    if (s->tls.tx_pending) {
        int fr = lab_tls_poll(&s->tls, lht_raw_tx, h);
        if (fr < 0) { lht_close_slot(h, idx, 1); return; }
        if (fr == 1) return; /* Still backpressured */
        if (s->tls.rx_raw_len >= 5u) {
            uint8_t pre_st = s->tls.state;
            int trc = lab_tls_on_rx(&s->tls, (int32_t)idx, 0, 0u,
                                    h->rng_salt, lht_raw_tx, h, lht_on_app_rx, h);
            if (trc != 0) {
                if (trc < 0) lht_log_kv(h, "[TLS!] ", pre_st, s->tls.rx_raw_len, 0);
                lht_close_slot(h, idx, 1);
                return;
            }
            if (!s->active) return;
        }
    }
    if (s->tls.state != LAB_TLS_ST_APP) return;

    if (s->tx_mode == LAB_HTTP_TX_PHYS) {
        if (h->dma_owner != (int8_t)idx) return;
        if (h->dma_inflight) {
            /* Incremental 256 KiB/tick double-buffer overlap: pre-read & encrypt the
             * opposite buffer in 4 small slices while CPU3 blasts dma_buf[dma_active_idx]
             * so uiTSK never stalls 250ms in a single tick (Issue #71)! */
            uint32_t other = (uint32_t)(h->dma_active_idx ^ 1u);
            if (!h->dma_fill_done[other] && (s->stage_len > 0u || s->file_rem > 0u)) {
                if (lht_dma_fill_chunks(h, idx, other, 1u) < 0)
                    lht_close_slot(h, idx, 1);
            }
            return;
        }
        /* Not inflight: prefer already-filled opposite buffer, finish any partial fill, or start new */
        uint32_t next = (h->dma_len[0] > 0u) ? 0u : ((h->dma_len[1] > 0u) ? 1u : (uint32_t)(h->dma_active_idx ^ 1u));
        if (!h->dma_fill_done[next]) {
            if (h->dma_len[next] == 0u && s->stage_len == 0u && s->file_rem == 0u) {
                lht_dma_finish(h, idx);
                if (s->active && s->rx_len > 0u) lht_try_parse_rx(h, idx);
                return;
            }
            if (lht_dma_fill_chunks(h, idx, next, 4u) <= 0) {
                lht_close_slot(h, idx, 1);
                return;
            }
        }
        if (lht_dma_submit(h, idx, next) < 0)
            lht_close_slot(h, idx, 1);
        return;
    }

    for (uint32_t burst = 0u; burst < LAB_HTTP_PUMP_BURST; ++burst) {
        if (s->tx_mode == LAB_HTTP_TX_BUF) {
            if (s->tx_off >= s->tx_len) {
                s->tx_mode = LAB_HTTP_TX_IDLE;
                h->last_activity_ms = lht_now_ms();
                break;
            }
            uint32_t chunk = s->tx_len - s->tx_off;
            if (chunk > LAB_TLS_MAX_PT_TX) chunk = LAB_TLS_MAX_PT_TX;
            int rc = lab_tls_send_enc(&s->tls, LAB_TLS_REC_APP, s->resp_buf + s->tx_off, chunk, lht_raw_tx, h);
            if (rc < 0) { lht_close_slot(h, idx, 1); return; }
            s->tx_off += chunk;
            if (rc == 1) return; /* Backpressured; retry next tick */
            if (s->tx_off >= s->tx_len) {
                s->tx_mode = LAB_HTTP_TX_IDLE;
                h->last_activity_ms = lht_now_ms();
                break;
            }
        } else if (s->tx_mode == LAB_HTTP_TX_FILE) {
            /* First flush any staged header/body plaintext */
            if (s->stage_len > 0u) {
                int rc = lab_tls_send_enc(&s->tls, LAB_TLS_REC_APP, s->stage, s->stage_len, lht_raw_tx, h);
                if (rc < 0) { lht_close_slot(h, idx, 1); return; }
                s->stage_len = 0u;
                if (rc == 1) return;
                continue;
            }
            if (s->file_rem == 0u || !s->fd_open) {
                if (s->fd_open && h->api && h->api->file_close) h->api->file_close(s->fd);
                s->fd_open = 0u;
                s->tx_mode = LAB_HTTP_TX_IDLE;
                break;
            }
            uint32_t want = (s->file_rem > LAB_HTTP_FILE_CHUNK) ? LAB_HTTP_FILE_CHUNK : s->file_rem;
            uint32_t got = (h->api && h->api->file_read) ? h->api->file_read(s->fd, s->stage, want) : 0u;
            if (got == 0u) {
                /* Premature EOF — close connection cleanly so client knows */
                lht_close_slot(h, idx, 1);
                return;
            }
            s->file_rem -= got;
            int rc = lab_tls_send_enc(&s->tls, LAB_TLS_REC_APP, s->stage, got, lht_raw_tx, h);
            if (rc < 0) { lht_close_slot(h, idx, 1); return; }
            if (s->file_rem == 0u && s->fd_open && h->api && h->api->file_close) {
                h->api->file_close(s->fd);
                s->fd_open = 0u;
            }
            if (rc == 1) return;
            if (s->file_rem == 0u) {
                s->tx_mode = LAB_HTTP_TX_IDLE;
                h->last_activity_ms = lht_now_ms();
                break;
            }
        } else {
            break;
        }
    }
    if (s->active && s->tx_mode == LAB_HTTP_TX_IDLE) {
        if (s->close_after_tx && !s->tls.tx_pending) {
            lht_close_slot(h, idx, 1);
            return;
        }
        if (s->rx_len > 0u)
            lht_try_parse_rx(h, idx);
    }
}

/* Send a small JSON response with custom HTTP status using slot's stage[] */
static void lht_send_small_json_status(LabHttpServer *h, uint32_t idx, const char *status, const char *json) {
    LabHttpSlot *s = &h->slots[idx];
    uint32_t jlen = lht_strlen(json);
    uint32_t pos = 0u;
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK, "HTTP/1.1 ");
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK, status);
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK, "\r\nContent-Type: application/json; charset=utf-8\r\nX-API-Code: 1\r\nContent-Length: ");
    lht_append_u32(s->stage, &pos, LAB_HTTP_FILE_CHUNK, jlen);
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK,
               s->close_after_tx ? "\r\nConnection: close\r\n\r\n" : "\r\nConnection: keep-alive\r\n\r\n");
    lht_append_n(s->stage, &pos, LAB_HTTP_FILE_CHUNK, json, jlen);
    s->tx_mode   = LAB_HTTP_TX_FILE; /* Reuses stage[] flush cleanly */
    s->stage_len = pos;
    s->file_rem  = 0u;
    lht_pump_slot(h, idx);
}

static void lht_send_small_json(LabHttpServer *h, uint32_t idx, const char *json) {
    lht_send_small_json_status(h, idx, "200 OK", json);
}

/* Send resp_buf[hdr_off..body_end] via TX_BUF (builds header directly into resp_buf: 0 B stack!) */
static void lht_begin_resp_buf(LabHttpServer *h, uint32_t idx, const char *status,
                               const char *ctype, uint32_t body_off, uint32_t body_len) {
    LabHttpSlot *s = &h->slots[idx];
    uint32_t hlen = 0u;
    lht_append(s->resp_buf, &hlen, body_off, "HTTP/1.1 ");
    lht_append(s->resp_buf, &hlen, body_off, status);
    lht_append(s->resp_buf, &hlen, body_off, "\r\nContent-Type: ");
    lht_append(s->resp_buf, &hlen, body_off, ctype);
    lht_append(s->resp_buf, &hlen, body_off, "\r\nContent-Length: ");
    lht_append_u32(s->resp_buf, &hlen, body_off, body_len);
    lht_append(s->resp_buf, &hlen, body_off,
               s->close_after_tx ? "\r\nConnection: close\r\n\r\n" : "\r\nConnection: keep-alive\r\n\r\n");
    if (body_off < hlen) return;
    if (body_off > hlen)
        ltls_memmove(s->resp_buf + (body_off - hlen), s->resp_buf, hlen);
    s->tx_mode    = LAB_HTTP_TX_BUF;
    s->tx_off     = body_off - hlen;
    s->tx_len     = body_off + body_len;
    lht_pump_slot(h, idx);
}

/* ========================= Endpoint Handlers ============================= */

static void lht_append_gal_item_json(LabHttpServer *h, uint8_t *buf, uint32_t *pos, uint32_t cap,
                                     const LabGalItem *it) {
    uint8_t d17[17];
    lab_gal_format_date17(d17, it);
    int is_vid = (it->type == LAB_GAL_TYPE_MP4 || it->type == LAB_GAL_TYPE_MOV);
    uint32_t sz = (it->jpg_size > 0u) ? it->jpg_size : it->raw_size;
    const char *ext = ".JPG";
    if (it->type == LAB_GAL_TYPE_MP4) ext = ".MP4";
    else if (it->type == LAB_GAL_TYPE_MOV) ext = ".MOV";
    else if (it->type == LAB_GAL_TYPE_RAW) ext = ".RW2";
    else if (it->is_hsp) ext = ".HSP";

    uint8_t dur6[6] = { '0', '0', '0', '0', '0', '0' };
    uint32_t vsecs = 0u;
    uint32_t vbr   = 0u;
    if (is_vid) {
        vsecs = lab_gal_probe_vid_dur(h->gal, it);
        vbr   = lab_gal_calc_vid_bitrate(it, vsecs);
        uint32_t hh = vsecs / 3600u;
        uint32_t mm = (vsecs % 3600u) / 60u;
        uint32_t ss = vsecs % 60u;
        if (hh > 99u) hh = 99u;
        lab_gal_wr2(dur6 + 0u, hh);
        lab_gal_wr2(dur6 + 2u, mm);
        lab_gal_wr2(dur6 + 4u, ss);
    }

    lht_append(buf, pos, cap, "{\"ImageId\":\"");
    lht_append_u32(buf, pos, cap, it->obj_id);
    lht_append(buf, pos, cap, "\",\"OriginalFileName\":\"");
    lht_append_json_esc(buf, pos, cap, it->base);
    lht_append(buf, pos, cap, ext);
    lht_append(buf, pos, cap, "\",\"Type\":");
    lht_append_u32(buf, pos, cap, it->type);
    lht_append(buf, pos, cap, ",\"Size\":");
    lht_append_u32(buf, pos, cap, sz);
    lht_append(buf, pos, cap, ",\"RawSize\":");
    lht_append_u32(buf, pos, cap, it->has_raw ? it->raw_size : 0u);
    lht_append(buf, pos, cap, ",\"Date\":\"");
    /* CRITICAL (C1410v.o + C1410v.M0): Date MUST be 14 (yyyyMMddHHmmss) or 17 chars!
     * An 8-char Date makes C1410v.o() return null -> NPE in C1410v.M0() str.indexOf("00000")! */
    lht_append_n(buf, pos, cap, (const char *)d17, 14u);
    lht_append(buf, pos, cap, "\",\"Time\":\"");
    lht_append_n(buf, pos, cap, (const char *)dur6, 6u);
    lht_append(buf, pos, cap, "\",\"DateWithMs\":\"");
    lht_append_n(buf, pos, cap, (const char *)d17, 17u);
    lht_append(buf, pos, cap, "\",\"Resolution\":\"");
    if (is_vid) {
        uint32_t vw = (it->vid_w > 0u && it->vid_h > 0u) ? (uint32_t)it->vid_w : 1920u;
        uint32_t vh = (it->vid_w > 0u && it->vid_h > 0u) ? (uint32_t)it->vid_h : 1080u;
        lht_append_u32(buf, pos, cap, vw);
        lht_append(buf, pos, cap, "x");
        lht_append_u32(buf, pos, cap, vh);
    } else {
        lht_append(buf, pos, cap, "6000x4000");
    }
    /* CRITICAL (iOS LUMIX Lab 3.1.0 Swift Codable + Android Gson/JSONObject):
     * Rating, BitRate, BurstType, BurstCount, HiresoMode, Synthesis MUST be JSON strings ("0")!
     * Android Gson & JSONObject.getInt() parse both int and string, whereas iOS Swift Codable
     * throws typeMismatch on unquoted int for those fields, aborting media-type decoding and
     * leaving every item defaulted to JPEG (Type=2) -> wrong badges & 99% MP4 transfer crash! */
    lht_append(buf, pos, cap, is_vid ? "\",\"Orientation\":0,\"Rating\":\"0\",\"SlotInfo\":\""
                                     : "\",\"Orientation\":1,\"Rating\":\"0\",\"SlotInfo\":\"");
    lht_append(buf, pos, cap, (it->slot_idx == 1u) ? "SD2" : "SD1");
    lht_append(buf, pos, cap,
               "\",\"PhotoStyle\":\"0000\",\"RealTimeLutName\":\"\",\"RealTimeLutName2\":\"\",\"BitRate\":\"");
    lht_append_u32(buf, pos, cap, vbr);
    lht_append(buf, pos, cap, "\",\"BurstType\":\"0\",\"BurstCount\":\"0\",\"HiresoMode\":\"0\",\"Synthesis\":\"0\"}");
}

static int lht_parse_date_filter(const char *body, uint32_t blen,
                                 uint16_t *out_y, uint8_t *out_m, uint8_t *out_d) {
    char dstr[20];
    if (!lht_json_get_str(body, blen, "Date", dstr, sizeof(dstr))) return 0;
    uint32_t n = lht_strlen(dstr);
    if (n < 8u) return 0;
    uint8_t c[8];
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (dstr[i] < '0' || dstr[i] > '9') return 0;
        c[i] = (uint8_t)(dstr[i] - '0');
    }
    *out_y = (uint16_t)((uint32_t)c[0] * 1000u + (uint32_t)c[1] * 100u + (uint32_t)c[2] * 10u + (uint32_t)c[3]);
    *out_m = (uint8_t)(c[4] * 10u + c[5]);
    *out_d = (uint8_t)(c[6] * 10u + c[7]);
    return (*out_y >= 2000u && *out_m >= 1u && *out_m <= 12u && *out_d >= 1u && *out_d <= 31u) ? 1 : 0;
}

static void lht_log_kv(LabHttpServer *h, const char *tag, uint32_t v1, uint32_t v2, const char *s1);

static void lht_handle_gallery_info(LabHttpServer *h, uint32_t idx, const char *body, uint32_t blen) {
    LabHttpSlot *s = &h->slots[idx];
    uint32_t start = 0u, limit = 50u;
    (void)lht_json_get_u32(body, blen, "StartIndex", &start);
    (void)lht_json_get_u32(body, blen, "Limit", &limit);
    if (limit == 0u || limit > 50u) limit = 50u;
    lab_gal_bind_slot(h->gal, h->gal->ui_cur_slot);
    if (start == 0u)
        lab_gal_scan_if_stale(h->gal, lht_now_ms(), 2000u);
    else
        lab_gal_scan(h->gal, 0);
    uint16_t fy = 0u; uint8_t fm = 0u, fd = 0u;
    int has_date = lht_parse_date_filter(body, blen, &fy, &fm, &fd);

    const uint32_t body_off = 256u;
    uint32_t pos = body_off;
    uint32_t cap = LAB_HTTP_RESP_CAP - 16u;
    lht_append(s->resp_buf, &pos, cap, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"StartIndex\":");
    lht_append_u32(s->resp_buf, &pos, cap, start);
    lht_append(s->resp_buf, &pos, cap, ",\"Limit\":");
    lht_append_u32(s->resp_buf, &pos, cap, limit);
    lht_append(s->resp_buf, &pos, cap, ",\"DataList\":[");

    uint32_t matched = 0u, emitted = 0u;
    for (uint32_t i = 0u; i < h->gal->item_count && emitted < limit; ++i) {
        const LabGalItem *it = &h->gal->items[i];
        if (has_date && (it->year != fy || it->month != fm || it->day != fd))
            continue;
        if (matched < start) {
            matched++;
            continue;
        }
        matched++;
        if (pos + 480u > cap) break;
        if (emitted > 0u) lht_append(s->resp_buf, &pos, cap, ",");
        lht_append_gal_item_json(h, s->resp_buf, &pos, cap, it);
        emitted++;
    }
    lht_append(s->resp_buf, &pos, LAB_HTTP_RESP_CAP, "]}}");
    lht_begin_resp_buf(h, idx, "200 OK", "application/json; charset=utf-8\r\nX-API-Code: 1", body_off, pos - body_off);
}

static void lht_log_kv(LabHttpServer *h, const char *tag, uint32_t v1, uint32_t v2, const char *s1) {
    if (!h || !S5_API_LOG_ENABLED(h->api) || !h->api->log_str) return;
    uint8_t buf[96];
    uint32_t p = 0u;
    lht_append(buf, &p, sizeof(buf) - 2u, tag);
    lht_append_u32(buf, &p, sizeof(buf) - 2u, v1);
    lht_append(buf, &p, sizeof(buf) - 2u, "/");
    lht_append_u32(buf, &p, sizeof(buf) - 2u, v2);
    if (s1 && s1[0]) {
        lht_append(buf, &p, sizeof(buf) - 2u, " ");
        lht_append(buf, &p, sizeof(buf) - 2u, s1);
    }
    buf[p++] = '\n';
    buf[p] = '\0';
    h->api->log_str((const char *)buf);
}

static uint32_t lht_tcache_slot_gen(const LabHttpServer *h, uint32_t obj_id, uint8_t *out_slot) {
    uint8_t sidx = (obj_id > 100000u) ? 1u : 0u;
    if (out_slot) *out_slot = sidx;
    return (h && h->gal) ? h->gal->slot_cache[sidx].scan_gen : 0u;
}

static void lht_tcache_invalidate(LabHttpServer *h, uint32_t obj_id) {
    if (!h) return;
    for (uint32_t i = 0u; i < LAB_HTTP_TCACHE_SLOTS; ++i) {
        if (h->tcache[i].valid && h->tcache[i].obj_id == obj_id)
            h->tcache[i].valid = 0u;
    }
}

static uint32_t lht_tcache_get(LabHttpServer *h, uint32_t obj_id, const LabGalItem *it,
                               uint8_t *dst, uint32_t cap) {
    if (!h || !it || !dst) return 0u;
    uint8_t sidx = 0u;
    uint32_t gen = lht_tcache_slot_gen(h, obj_id, &sidx);
    for (uint32_t i = 0u; i < LAB_HTTP_TCACHE_SLOTS; ++i) {
        LabThumbCacheEntry *e = &h->tcache[i];
        if (e->valid && e->obj_id == obj_id && e->slot_idx == sidx && e->scan_gen == gen &&
            e->jpg_size == it->jpg_size && e->raw_size == it->raw_size &&
            e->type == it->type && e->len > 0u && e->len <= cap) {
            e->last_use = ++h->tcache_tick;
            ltls_memcpy(dst, e->data, e->len);
            return e->len;
        }
    }
    return 0u;
}

static void lht_tcache_put(LabHttpServer *h, uint32_t obj_id, const LabGalItem *it,
                           const uint8_t *src, uint32_t len) {
    if (!h || !it || !src || len == 0u) return;
    if (len > LAB_HTTP_TCACHE_MAX) {
        lht_tcache_invalidate(h, obj_id);
        return;
    }
    uint8_t sidx = 0u;
    uint32_t gen = lht_tcache_slot_gen(h, obj_id, &sidx);
    uint32_t best = 0u;
    uint32_t oldest = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < LAB_HTTP_TCACHE_SLOTS; ++i) {
        LabThumbCacheEntry *e = &h->tcache[i];
        if (!e->valid || e->obj_id == obj_id) { best = i; break; }
        if (e->last_use < oldest) { oldest = e->last_use; best = i; }
    }
    LabThumbCacheEntry *e = &h->tcache[best];
    e->obj_id   = obj_id;
    e->jpg_size = it->jpg_size;
    e->raw_size = it->raw_size;
    e->scan_gen = gen;
    e->slot_idx = sidx;
    e->type     = it->type;
    e->len      = (uint16_t)len;
    e->last_use = ++h->tcache_tick;
    e->valid    = 1u;
    ltls_memcpy(e->data, src, len);
}

static void lht_handle_gallery_thumb(LabHttpServer *h, uint32_t idx, const char *body, uint32_t blen) {
    LabHttpSlot *s = &h->slots[idx];
    uint32_t obj_id = 0u;
    if (!lht_json_get_u32(body, blen, "ImageId", &obj_id)) {
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":400,\"Messages\":\"bad id\"}}");
        return;
    }
    const uint32_t body_off = 256u;
    const LabGalItem *it = lab_gal_find(h->gal, obj_id);
    uint32_t tlen = lht_tcache_get(h, obj_id, it, s->resp_buf + body_off, LAB_HTTP_RESP_CAP - body_off);
    if (tlen == 0u) {
        tlen = lab_gal_extract_exif_thumb(h->gal, obj_id,
                                          h->thumb_scratch, LAB_HTTP_THUMB_SCRATCH);
        if (tlen == 0u || tlen > LAB_HTTP_RESP_CAP - body_off) {
            if (!it) it = lab_gal_find(h->gal, obj_id);
            lht_log_kv(h, "[TH!] ", obj_id, it ? it->type : 99u, tlen > 0u ? "big" : "miss");
            lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":404,\"Messages\":\"no thumb\"}}");
            return;
        }
        ltls_memcpy(s->resp_buf + body_off, h->thumb_scratch, tlen);
        if (!it) it = lab_gal_find(h->gal, obj_id);
        lht_tcache_put(h, obj_id, it, h->thumb_scratch, tlen);
    }
    lht_begin_resp_buf(h, idx, "200 OK", "application/octet-stream", body_off, tlen);
}

static void lht_handle_media_image(LabHttpServer *h, uint32_t idx, const char *body, uint32_t blen,
                                   int has_range, uint32_t r_start, uint32_t r_end) {
    LabHttpSlot *s = &h->slots[idx];
    uint32_t obj_id = 0u, mtype = 0u;
    if (!lht_json_get_u32(body, blen, "ImageId", &obj_id)) {
        lht_log_kv(h, "[IMG!id] ", blen, (uint32_t)has_range, 0);
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":400,\"Messages\":\"bad id\"}}");
        return;
    }
    (void)lht_json_get_u32(body, blen, "Type", &mtype);
    const LabGalItem *it = lab_gal_find(h->gal, obj_id);
    if (!it) {
        lht_log_kv(h, "[IMG!nf] ", obj_id, h->gal->item_count, 0);
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":404,\"Messages\":\"not found\"}}");
        return;
    }
    int is_vid = (it->type == LAB_GAL_TYPE_MP4 || it->type == LAB_GAL_TYPE_MOV);
    int want_raw = !is_vid && ((mtype == 1u && it->has_raw) || (!it->has_jpg && it->has_raw));
    uint32_t total = want_raw ? it->raw_size : it->jpg_size;
    if (total == 0u) {
        lht_log_kv(h, "[IMG!0] ", obj_id, mtype, 0);
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":404,\"Messages\":\"empty\"}}");
        return;
    }
    uint32_t start = has_range ? r_start : 0u;
    if (start >= total || start >= 0x80000000u || (has_range && r_end < start)) {
        lht_log_kv(h, "[IMG!rng] ", start, total, 0);
        lht_send_small_json_status(h, idx, "416 Range Not Satisfiable",
                                   "{\"Header\":{\"ResponseCode\":416,\"Messages\":\"range\"}}");
        return;
    }
    uint32_t end = (has_range && r_end < total) ? r_end : (total - 1u);
    uint32_t send_len = end - start + 1u;

    char fpath[56];
    lab_gal_build_path(h->gal, fpath, it, want_raw);
    uint32_t fd = 0u;
    if (!h->api || !h->api->file_open || h->api->file_open(fpath, S5_FOPEN_READ, &fd) != 0) {
        lht_log_kv(h, "[IMG!op] ", obj_id, total, fpath);
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":500,\"Messages\":\"open\"}}");
        return;
    }
    if (start > 0u && h->api->file_seek && h->api->file_seek(fd, (int32_t)start, S5_SEEK_SET) != 0) {
        if (h->api->file_close) h->api->file_close(fd);
        lht_log_kv(h, "[IMG!sk] ", start, total, fpath);
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":500,\"Messages\":\"seek\"}}");
        return;
    }
    lht_log_kv(h, "[IMG OK] ", obj_id, send_len, fpath);

    /* CRITICAL (LlcService.java:841-852,892):
     *   - Content-Type MUST contain "application/octet-stream"
     *   - Content-Range uses Panasonic's "bytes <totalFileSize>" format! */
    uint32_t pos = 0u;
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK, has_range ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n");
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK, "Content-Type: application/octet-stream\r\nContent-Length: ");
    lht_append_u32(s->stage, &pos, LAB_HTTP_FILE_CHUNK, send_len);
    if (has_range) {
        lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK, "\r\nContent-Range: bytes ");
        lht_append_u32(s->stage, &pos, LAB_HTTP_FILE_CHUNK, total);
    }
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK,
               s->close_after_tx ? "\r\nConnection: close\r\n\r\n" : "\r\nConnection: keep-alive\r\n\r\n");

    s->fd        = fd;
    s->fd_open   = 1u;
    s->file_rem  = send_len;
    s->stage_len = pos;
    h->gal->files_sent++;
    if (h->api && h->api->net_send_phys && h->dma_owner < 0 && !h->dma_inflight && !s->tls.tx_pending) {
        h->dma_owner        = (int8_t)idx;
        h->dma_active_idx   = 1u; /* Next buffer to fill/send is 0 */
        h->dma_len[0]       = 0u;
        h->dma_len[1]       = 0u;
        h->dma_fill_done[0] = 0u;
        h->dma_fill_done[1] = 0u;
        h->dma_t0_ms        = lht_now_ms();
        h->dma_bytes        = 0u;
        s->tx_mode          = LAB_HTTP_TX_PHYS;
    } else {
        s->tx_mode          = LAB_HTTP_TX_FILE;
    }
    lht_pump_slot(h, idx);
}

static void lht_handle_lut_info(LabHttpServer *h, uint32_t idx) {
    LabHttpSlot *s = &h->slots[idx];
    lab_lut_refresh(h->lut);
    const uint32_t body_off = 256u;
    uint32_t pos = body_off;
    uint32_t cap = LAB_HTTP_RESP_CAP - 16u;
    lht_append(s->resp_buf, &pos, cap, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"DataList\":[");
    for (uint32_t i = 0u; i < LAB_LUT_MAX_SLOTS; ++i) {
        const LabLutSlot *sl = &h->lut->slots[i];
        if (i > 0u) lht_append(s->resp_buf, &pos, cap, ",");
        lht_append(s->resp_buf, &pos, cap, "{\"LutId\":");
        lht_append_u32(s->resp_buf, &pos, cap, i + 1u);
        if (sl->used) {
            lht_append(s->resp_buf, &pos, cap, ",\"LutName\":\"");
            lht_append_json_esc(s->resp_buf, &pos, cap, sl->name);
            lht_append(s->resp_buf, &pos, cap,
                       "\",\"LutType\":3,\"PhotoStyle\":\"V-Log\",\"LutGrainEffect\":-1,"
                       "\"LutColorNoise\":-1,\"LutSharpness\":-1,\"LutNoiseReduction\":-1,"
                       "\"Visibility\":");
            lht_append_u32(s->resp_buf, &pos, cap, sl->visible ? 1u : 0u);
            lht_append(s->resp_buf, &pos, cap, ",\"Selectable\":1}");
        } else {
            /* CRITICAL (p051e5/E1.java:68-82): LutId == -1 hides the row as View.INVISIBLE!
             * Empty user slots MUST carry their real LutId (1..39), LutType=3, empty LutName,
             * and Selectable=1 so LUMIX Lab renders "Set1".."Set39" as valid upload targets! */
            lht_append(s->resp_buf, &pos, cap,
                       ",\"LutName\":\"\",\"LutType\":3,\"PhotoStyle\":\"\","
                       "\"LutGrainEffect\":-1,\"LutColorNoise\":-1,\"LutSharpness\":-1,"
                       "\"LutNoiseReduction\":-1,\"Visibility\":1,\"Selectable\":1}");
        }
    }
    lht_append(s->resp_buf, &pos, LAB_HTTP_RESP_CAP, "]}}");
    lht_begin_resp_buf(h, idx, "200 OK", "application/json; charset=utf-8\r\nX-API-Code: 1", body_off, pos - body_off);
}

static void lht_handle_lut_file(LabHttpServer *h, uint32_t idx, const char *body, uint32_t blen) {
    LabHttpSlot *s = &h->slots[idx];
    uint32_t lut_id = 0u;
    if (!lht_json_get_u32(body, blen, "LutId", &lut_id) || lut_id < 1u || lut_id > LAB_LUT_MAX_SLOTS) {
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":404,\"Messages\":\"bad slot\"}}");
        return;
    }
    lab_lut_refresh(h->lut);
    const LabLutSlot *sl = &h->lut->slots[lut_id - 1u];
    if (!sl->used || sl->file_size == 0u) {
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":404,\"Messages\":\"empty slot\"}}");
        return;
    }
    char fpath[32];
    lab_lut_make_path(fpath, sl->fname83);
    uint32_t fd = 0u;
    if (!h->api || !h->api->file_open || h->api->file_open(fpath, S5_FOPEN_READ, &fd) != 0) {
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":500,\"Messages\":\"open\"}}");
        return;
    }
    uint32_t pos = 0u;
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK,
               "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: ");
    lht_append_u32(s->stage, &pos, LAB_HTTP_FILE_CHUNK, sl->file_size);
    lht_append(s->stage, &pos, LAB_HTTP_FILE_CHUNK,
               s->close_after_tx ? "\r\nConnection: close\r\n\r\n" : "\r\nConnection: keep-alive\r\n\r\n");
    s->fd        = fd;
    s->fd_open   = 1u;
    s->file_rem  = sl->file_size;
    s->stage_len = pos;
    s->tx_mode   = LAB_HTTP_TX_FILE;
    lht_pump_slot(h, idx);
}

static int lht_check_auth_hdr(const LabHttpServer *h, const char *val, uint32_t vlen) {
    /* Strip optional whitespace & Panasonic single/double quotes: 'Bearer <tok>' / Bearer <tok> / <tok> */
    while (vlen > 0u && (*val == ' ' || *val == '\t' || *val == '\'' || *val == '"')) { val++; vlen--; }
    while (vlen > 0u && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t' ||
                         val[vlen - 1u] == '\'' || val[vlen - 1u] == '"')) { vlen--; }
    if (vlen >= 7u && lht_hdr_eq_ci(val, 7u, "Bearer ")) {
        val += 7u;
        vlen -= 7u;
        while (vlen > 0u && *val == ' ') { val++; vlen--; }
    }
    uint32_t elen = lht_strlen(h->auth_token);
    if (elen == 0u || vlen != elen) return 0;
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < elen; ++i)
        diff |= (uint8_t)(val[i] ^ h->auth_token[i]);
    return (diff == 0u) ? 1 : 0;
}

static void lht_strip_lut_ext(char *fname, uint32_t *io_len) {
    uint32_t flen = *io_len;
    if (flen > 5u && fname[flen - 5u] == '.' && lht_hdr_eq_ci(fname + flen - 4u, 4u, "cube")) {
        flen -= 5u;
        fname[flen] = '\0';
    } else if (flen > 4u && fname[flen - 4u] == '.' &&
               (lht_hdr_eq_ci(fname + flen - 3u, 3u, "cub") ||
                lht_hdr_eq_ci(fname + flen - 3u, 3u, "vlt"))) {
        flen -= 4u;
        fname[flen] = '\0';
    }
    *io_len = flen;
}

static void lht_gen_auth_token(LabHttpServer *h, uint32_t salt) {
    static const char k_hex[] = "0123456789ABCDEF";
    uint8_t tb[8];
    ltls_rand_bytes(tb, sizeof(tb), salt);
    for (uint32_t i = 0u; i < 8u; ++i) {
        h->auth_token[i * 2u + 0u] = k_hex[(tb[i] >> 4) & 0xFu];
        h->auth_token[i * 2u + 1u] = k_hex[tb[i] & 0xFu];
    }
    h->auth_token[16] = '\0';
}

static void lht_dispatch_req(LabHttpServer *h, uint32_t idx,
                             const char *path, uint32_t plen,
                             const uint8_t *body, uint32_t blen,
                             int has_range, uint32_t r_start, uint32_t r_end, int auth_ok) {
    const char *jb = (const char *)body;
    h->req_count++;
    h->last_activity_ms = lht_now_ms();

    if (lht_streq(path, plen, "/auth")) {
        /* Refresh AuthToken once on first /auth (after CPU3 s5netd populated /dev/urandom entropy) */
        if (!h->auth_issued) {
            h->auth_issued = 1u;
            lht_gen_auth_token(h, h->rng_salt ^ lht_now_ms() ^ 0xA770E411u);
        }
        lht_log_kv(h, "[H] ", idx, h->req_count, "/auth");
        uint8_t tmp[128];
        uint32_t p = 0u;
        lht_append(tmp, &p, sizeof(tmp) - 1u,
                   "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"AuthToken\":\"");
        lht_append(tmp, &p, sizeof(tmp) - 1u, h->auth_token);
        lht_append(tmp, &p, sizeof(tmp) - 1u, "\"}}");
        tmp[p] = '\0';
        lht_send_small_json(h, idx, (const char *)tmp);
        return;
    }
    if (!auth_ok) {
        lht_send_small_json_status(h, idx, "401 Unauthorized",
                                   "{\"Header\":{\"ResponseCode\":401,\"Messages\":\"Unauthorized\"},\"Data\":{\"Result\":1}}");
        return;
    }
    if (lht_streq(path, plen, "/media/gallery/current-sd")) {
        char sd[8];
        sd[0] = '\0';
        if (lht_json_get_str(jb, blen, "CurrentSd", sd, sizeof(sd))) {
            uint8_t nslot = (sd[0] == 'S' && sd[1] == 'D' && sd[2] == '2') ? 1u : 0u;
            h->gal->ui_cur_slot = nslot;
            lab_gal_bind_slot(h->gal, nslot);
        }
        lht_send_small_json(h, idx,
            "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\",\"X-API-Code\":1},\"Data\":{\"Result\":0}}");
        return;
    }
    if (lht_streq(path, plen, "/media/gallery/count") || lht_streq(path, plen, "/media/transfer/count")) {
        lab_gal_bind_slot(h->gal, h->gal->ui_cur_slot);
        /* 2 s debounce avoids redundant rescans in a single burst while ensuring
         * newly taken photos appear immediately on pull-to-refresh (0 ms when empty). */
        lab_gal_scan_if_stale(h->gal, lht_now_ms(), 2000u);
        uint32_t cnt = h->gal->item_count;
        uint16_t fy = 0u; uint8_t fm = 0u, fd = 0u;
        if (lht_parse_date_filter(jb, blen, &fy, &fm, &fd)) {
            cnt = 0u;
            for (uint32_t i = 0u; i < h->gal->item_count; ++i) {
                if (h->gal->items[i].year == fy && h->gal->items[i].month == fm && h->gal->items[i].day == fd)
                    cnt++;
            }
        }
        uint8_t tmp[96];
        uint32_t p = 0u;
        lht_append(tmp, &p, sizeof(tmp) - 1u, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Count\":");
        lht_append_u32(tmp, &p, sizeof(tmp) - 1u, cnt);
        lht_append(tmp, &p, sizeof(tmp) - 1u, "}}");
        tmp[p] = '\0';
        lht_send_small_json(h, idx, (const char *)tmp);
        return;
    }
    if (lht_streq(path, plen, "/media/gallery/info") || lht_streq(path, plen, "/media/transfer/info")) {
        lht_handle_gallery_info(h, idx, jb, blen);
        return;
    }
    if (lht_streq(path, plen, "/media/gallery/thumbnail")) {
        lht_handle_gallery_thumb(h, idx, jb, blen);
        return;
    }
    if (lht_streq(path, plen, "/media/image")) {
        lht_handle_media_image(h, idx, jb, blen, has_range, r_start, r_end);
        return;
    }
    if (lht_streq(path, plen, "/media/transfer/notify")) {
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0}}");
        return;
    }
    if (lht_streq(path, plen, "/lut/info")) {
        lht_handle_lut_info(h, idx);
        return;
    }
    if (lht_streq(path, plen, "/lut/send-prepare")) {
        uint32_t lut_id = 0u, fsize = 0u;
        char fname[LAB_LUT_NAME_CAP];
        fname[0] = '\0';
        (void)lht_json_get_u32(jb, blen, "LutId", &lut_id);
        (void)lht_json_get_u32(jb, blen, "FileSize", &fsize);
        (void)lht_json_get_str(jb, blen, "filename", fname, sizeof(fname));
        uint32_t flen = lht_strlen(fname);
        lht_strip_lut_ext(fname, &flen);
        if (lut_id < 1u || lut_id > LAB_LUT_MAX_SLOTS ||
            lab_lut_start_upload(h->lut, lut_id - 1u, (const uint8_t *)fname, flen) != 0) {
            lht_send_small_json(h, idx,
                "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":1,\"bufsize\":0,\"errorinfo\":\"slot\"}}");
            return;
        }
        h->lut_rx_active = 1u;
        h->lut_rx_slot   = (int8_t)idx;
        h->lut_rx_total  = fsize;
        h->lut_rx_got    = 0u;
        uint8_t tmp[128];
        uint32_t p = 0u;
        lht_append(tmp, &p, sizeof(tmp) - 1u,
                   "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0,\"bufsize\":");
        lht_append_u32(tmp, &p, sizeof(tmp) - 1u, LAB_HTTP_LUT_CHUNK);
        lht_append(tmp, &p, sizeof(tmp) - 1u, ",\"errorinfo\":\"\"}}");
        tmp[p] = '\0';
        lht_send_small_json(h, idx, (const char *)tmp);
        return;
    }
    if (lht_streq(path, plen, "/lut/send")) {
        if (!h->lut_rx_active) {
            lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":1}}");
            return;
        }
        /* OkHttp may rotate keep-alive sockets mid-upload; track current carrier slot */
        h->lut_rx_slot = (int8_t)idx;
        int is_first = (h->lut_rx_got == 0u) ? 1 : 0;
        h->lut_rx_got += blen;
        int is_last = (h->lut_rx_total == 0u || h->lut_rx_got >= h->lut_rx_total) ? 1 : 0;
        int rc = lab_lut_upload_chunk(h->lut, body, blen, is_first, is_last);
        if (is_last || rc != 0) {
            h->lut_rx_active = 0u;
            h->lut_rx_slot   = -1;
        }
        lht_send_small_json(h, idx, (rc == 0)
            ? "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0}}"
            : "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":1}}");
        return;
    }
    if (lht_streq(path, plen, "/lut/abort-send")) {
        lab_lut_cancel_upload(h->lut);
        h->lut_rx_active = 0u;
        h->lut_rx_slot   = -1;
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0}}");
        return;
    }
    if (lht_streq(path, plen, "/lut/delete")) {
        uint32_t lut_id = 0u;
        int rc = -1;
        if (lht_json_get_u32(jb, blen, "LutId", &lut_id) && lut_id >= 1u && lut_id <= LAB_LUT_MAX_SLOTS)
            rc = lab_lut_delete_slot(h->lut, lut_id - 1u);
        lht_send_small_json(h, idx, (rc == 0)
            ? "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0}}"
            : "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":1}}");
        return;
    }
    if (lht_streq(path, plen, "/lut/rename")) {
        uint32_t lut_id = 0u;
        char nname[LAB_LUT_NAME_CAP];
        int rc = -1;
        if (lht_json_get_u32(jb, blen, "LutId", &lut_id) && lut_id >= 1u && lut_id <= LAB_LUT_MAX_SLOTS &&
            lht_json_get_str(jb, blen, "LutRename", nname, sizeof(nname)))
            rc = lab_lut_rename_slot(h->lut, lut_id - 1u, nname, lht_strlen(nname));
        lht_send_small_json(h, idx, (rc == 0)
            ? "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0}}"
            : "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":1}}");
        return;
    }
    if (lht_streq(path, plen, "/lut/rearrange")) {
        uint32_t a = 0u, b = 0u;
        if (lht_json_get_u32(jb, blen, "PrimeId", &a) && lht_json_get_u32(jb, blen, "DestinationId", &b) &&
            a >= 1u && a <= LAB_LUT_MAX_SLOTS && b >= 1u && b <= LAB_LUT_MAX_SLOTS)
            (void)lab_lut_rearrange_slots(h->lut, a - 1u, b - 1u);
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0}}");
        return;
    }
    if (lht_streq(path, plen, "/lut/set-display-setting")) {
        uint32_t lut_id = 0u, sel = 1u;
        if (lht_json_get_u32(jb, blen, "LutId", &lut_id) && lut_id >= 1u && lut_id <= LAB_LUT_MAX_SLOTS) {
            /* Official LUMIX Lab LutCameraPostBean sends "Visibility" (fallback to "Selectable") */
            if (!lht_json_get_u32(jb, blen, "Visibility", &sel))
                (void)lht_json_get_u32(jb, blen, "Selectable", &sel);
            (void)lab_lut_set_vis_slot(h->lut, lut_id - 1u, sel ? 1u : 0u);
        }
        lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0}}");
        return;
    }
    if (lht_streq(path, plen, "/lut/file")) {
        lht_handle_lut_file(h, idx, jb, blen);
        return;
    }
    if (lht_streq(path, plen, "/remote/get-state")) {
        lht_send_small_json(h, idx,
            "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0,\"Mode\":\"play\"}}");
        return;
    }

    lht_log_kv(h, "[H?] ", blen, idx, path);
    if ((plen >= 12u && lht_hdr_eq_ci(path, 12u, "/photostyle/")) ||
        (plen >= 8u && lht_hdr_eq_ci(path, 8u, "/remote/"))) {
        lht_send_small_json_status(h, idx, "404 Not Found",
            "{\"Header\":{\"ResponseCode\":404,\"Messages\":\"Unsupported\"},\"Data\":{\"Result\":1}}");
        return;
    }
    lht_send_small_json(h, idx, "{\"Header\":{\"ResponseCode\":200,\"Messages\":\"\"},\"Data\":{\"Result\":0}}");
}

/* ========================= HTTP/1.1 Framing Parser ======================= */

static void lht_try_parse_rx(LabHttpServer *h, uint32_t idx) {
    LabHttpSlot *s = &h->slots[idx];
    if (s->in_parse) return;
    s->in_parse = 1u;
    while (s->active && s->tx_mode == LAB_HTTP_TX_IDLE) {
        /* Find \r\n\r\n header terminator */
        uint32_t hdr_end = 0u;
        for (uint32_t i = 0u; i + 3u < s->rx_len; ++i) {
            if (s->rx[i] == '\r' && s->rx[i + 1u] == '\n' &&
                s->rx[i + 2u] == '\r' && s->rx[i + 3u] == '\n') {
                hdr_end = i + 4u;
                break;
            }
        }
        if (hdr_end == 0u) break;

        /* Parse request line: METHOD SP PATH SP HTTP/1.x */
        const char *rx = (const char *)s->rx;
        uint32_t p = 0u;
        while (p < hdr_end && rx[p] != ' ' && rx[p] != '\r') p++;
        while (p < hdr_end && rx[p] == ' ') p++;
        uint32_t path_s = p;
        while (p < hdr_end && rx[p] != ' ' && rx[p] != '?' && rx[p] != '\r') p++;
        uint32_t path_len = p - path_s;

        /* Scan headers for Content-Length, Range, Connection, and Authorization */
        uint32_t clen = 0u;
        int has_range = 0;
        int auth_ok = 0;
        int want_close = 0;
        uint32_t r_start = 0u, r_end = 0u;
        while (p < hdr_end && rx[p] != '\n') p++;
        if (p < hdr_end) p++;
        while (p + 2u < hdr_end) {
            uint32_t ls = p;
            while (p < hdr_end && rx[p] != '\r' && rx[p] != '\n') p++;
            uint32_t le = p;
            if (p < hdr_end && rx[p] == '\r') p++;
            if (p < hdr_end && rx[p] == '\n') p++;
            if (le == ls) break;

            uint32_t colon = ls;
            while (colon < le && rx[colon] != ':') colon++;
            if (colon >= le) continue;
            uint32_t vs = colon + 1u;
            while (vs < le && (rx[vs] == ' ' || rx[vs] == '\t')) vs++;

            if (lht_hdr_eq_ci(rx + ls, colon - ls, "Content-Length")) {
                clen = lht_parse_u32(rx + vs, rx + le, 0);
            } else if (lht_hdr_eq_ci(rx + ls, colon - ls, "Authorization")) {
                auth_ok = lht_check_auth_hdr(h, rx + vs, le - vs);
            } else if (lht_hdr_eq_ci(rx + ls, colon - ls, "Connection")) {
                if (lht_hdr_eq_ci(rx + vs, le - vs, "close")) want_close = 1;
            } else if (lht_hdr_eq_ci(rx + ls, colon - ls, "Range")) {
                /* Range: bytes=<start>-<end> */
                const char *rp = rx + vs;
                const char *rend = rx + le;
                while (rp < rend && *rp != '=') rp++;
                if (rp < rend && *rp == '=') {
                    rp++;
                    const char *next = rp;
                    r_start = lht_parse_u32(rp, rend, &next);
                    if (next > rp && next < rend && *next == '-') {
                        next++;
                        const char *next2 = next;
                        r_end = lht_parse_u32(next, rend, &next2);
                        if (next2 == next) r_end = 0xFFFFFFFFu;
                        has_range = 1;
                    }
                }
            }
        }

        if (hdr_end > LAB_HTTP_RX_CAP || clen > LAB_HTTP_RX_CAP - hdr_end) {
            lht_close_slot(h, idx, 1);
            break;
        }
        if (s->rx_len - hdr_end < clen) break; /* Wait for complete HTTP body */

        /* Dispatch! */
        s->close_after_tx = (uint8_t)want_close;
        s->last_active_ms = lht_now_ms();
        char path_copy[64];
        uint32_t cp = (path_len >= sizeof(path_copy)) ? (sizeof(path_copy) - 1u) : path_len;
        ltls_memcpy(path_copy, rx + path_s, cp);
        path_copy[cp] = '\0';

        lht_dispatch_req(h, idx, path_copy, cp, s->rx + hdr_end, clen,
                         has_range, r_start, r_end, auth_ok);
        if (!s->active) break;

        /* Consume this HTTP request from rx[] */
        uint32_t total_req = hdr_end + clen;
        if (total_req < s->rx_len) {
            ltls_memmove(s->rx, s->rx + total_req, s->rx_len - total_req);
            s->rx_len -= total_req;
        } else {
            s->rx_len = 0u;
        }
    }
    s->in_parse = 0u;
}

static void lht_on_app_rx(void *ctx, int32_t slot_i, const uint8_t *pt, uint32_t len) {
    LabHttpServer *h = (LabHttpServer *)ctx;
    if (!h || slot_i < 0 || slot_i >= (int32_t)LAB_HTTP_MAX_CONNS) return;
    uint32_t idx = (uint32_t)slot_i;
    LabHttpSlot *s = &h->slots[idx];

    if (s->rx_len + len > LAB_HTTP_RX_CAP) {
        lht_close_slot(h, idx, 1);
        return;
    }
    ltls_memcpy(s->rx + s->rx_len, pt, len);
    s->rx_len += len;
    lht_try_parse_rx(h, idx);
}

/* ========================= s5_net TCP Callbacks ========================== */

static void lht_on_accept(void *ctx, int32_t listener_id, int32_t conn_id,
                          uint32_t peer_ipv4_be, uint16_t peer_port) {
    LabHttpServer *h = (LabHttpServer *)ctx;
    (void)listener_id; (void)peer_ipv4_be; (void)peer_port;
    if (!h || !h->running) return;
    int free_i = -1;
    for (uint32_t i = 0u; i < LAB_HTTP_MAX_CONNS; ++i) {
        if (!h->slots[i].active) { free_i = (int)i; break; }
    }
    if (free_i < 0) {
        /* Issue #79: evict oldest idle keep-alive slot instead of dropping gallery thumbnails! */
        uint32_t now = lht_now_ms();
        uint32_t best_age = 0u;
        int evict_i = -1;
        for (uint32_t i = 0u; i < LAB_HTTP_MAX_CONNS; ++i) {
            LabHttpSlot *cand = &h->slots[i];
            if (cand->active && cand->tx_mode == LAB_HTTP_TX_IDLE &&
                cand->tls.state == LAB_TLS_ST_APP && !cand->tls.tx_pending &&
                cand->rx_len == 0u && h->dma_owner != (int8_t)i &&
                (!h->lut_rx_active || h->lut_rx_slot != (int8_t)i)) {
                uint32_t age = now - cand->last_active_ms;
                if (evict_i < 0 || age >= best_age) {
                    evict_i = (int)i;
                    best_age = age;
                }
            }
        }
        if (evict_i >= 0) {
            lht_close_slot(h, (uint32_t)evict_i, 1);
            free_i = evict_i;
        }
    }
    if (free_i < 0) {
        S5_API_LOG(h->api, "[H] !full\n");
        if (h->api && h->api->net_tcp_close) (void)h->api->net_tcp_close(conn_id);
        return;
    }
    LabHttpSlot *s = &h->slots[free_i];
    ltls_memset(s, 0u, (uint32_t)sizeof(*s));
    s->active         = 1u;
    s->conn_id        = conn_id;
    s->last_active_ms = lht_now_ms();
    h->last_activity_ms = s->last_active_ms;
    lab_tls_conn_reset(&s->tls, conn_id);
}

static void lht_on_event(void *ctx, int32_t conn_id, uint32_t ev_type,
                         const uint8_t *data, uint32_t len) {
    LabHttpServer *h = (LabHttpServer *)ctx;
    if (!h) return;

    if (ev_type == S5_NET_EV_PHYS_DONE && data && len >= sizeof(S5NetSendPhysDone)) {
        const S5NetSendPhysDone *done = (const S5NetSendPhysDone *)data;
        if (done->token != h->dma_token) return;
        h->dma_inflight = 0u;
        h->last_activity_ms = lht_now_ms();
        uint32_t cur = h->dma_active_idx;
        uint32_t expected = h->dma_len[cur];
        h->dma_len[cur] = 0u;
        if (!h->running) return;
        int idx = lht_find_slot(h, conn_id);
        if (idx < 0 || h->dma_owner != (int8_t)idx || h->slots[idx].tx_mode != LAB_HTTP_TX_PHYS)
            return;
        if (done->bytes_or_err <= 0 || (uint32_t)done->bytes_or_err != expected) {
            lht_close_slot(h, (uint32_t)idx, 1);
            return;
        }
        /* Instantly chain the already pre-encrypted opposite buffer (0 ms DMA gap!) */
        lht_pump_slot(h, (uint32_t)idx);
        return;
    }
    if (ev_type == S5_NET_EV_LISTEN_CLOSED) {
        if (h->listener_id >= 0 && conn_id == h->listener_id) {
            h->listener_id = -1;
            h->running     = 0u;
        }
        return;
    }
    if (!h->running) return;

    if (h->state_lock) h->state_lock();
    if (!h->running) {
        if (h->state_unlock) h->state_unlock();
        return;
    }
    int idx = lht_find_slot(h, conn_id);
    if (idx < 0) {
        if (h->state_unlock) h->state_unlock();
        return;
    }

    if (ev_type == S5_NET_EV_CLOSED) {
        lht_close_slot(h, (uint32_t)idx, 0);
        if (h->state_unlock) h->state_unlock();
        return;
    }
    if (ev_type == S5_NET_EV_TICK) {
        uint32_t now = lht_now_ms();
        LabHttpSlot *s = &h->slots[idx];
        /* 15s Plan B DMA watchdog safety net (prevents permanent dma_inflight wedge) */
        if (h->dma_inflight && h->dma_owner == (int8_t)idx && now != 0u &&
            h->dma_submit_ms != 0u && (now - h->dma_submit_ms) >= 15000u) {
            S5_API_LOG(h->api, "[DMA] timeout!\n");
            h->dma_inflight = 0u;
            lht_close_slot(h, (uint32_t)idx, 1);
            if (h->state_unlock) h->state_unlock();
            return;
        }
        /* Expire idle keep-alive AND Slow-Loris stalled sockets after 30s of inactivity
         * (covers partial HTTP headers/bodies, stalled TLS handshakes, and stalled TX). */
        if (now != 0u && s->last_active_ms != 0u && (now - s->last_active_ms) >= 30000u &&
            !(h->dma_inflight && h->dma_owner == (int8_t)idx) &&
            (!h->lut_rx_active || h->lut_rx_slot != (int8_t)idx)) {
            lht_close_slot(h, (uint32_t)idx, 1);
            if (h->state_unlock) h->state_unlock();
            return;
        }
        lht_pump_slot(h, (uint32_t)idx);
        if (h->state_unlock) h->state_unlock();
        return;
    }
    if (ev_type == S5_NET_EV_DATA && data && len > 0u) {
        h->rng_salt += 0x9E3779B9u ^ len ^ (uint32_t)conn_id;
        LabHttpSlot *s = &h->slots[idx];
        s->last_active_ms = lht_now_ms();
        h->last_activity_ms = s->last_active_ms;
        uint8_t pre_st = s->tls.state;
        int trc = lab_tls_on_rx(&s->tls, idx, (const uint8_t *)data, len,
                                h->rng_salt, lht_raw_tx, h, lht_on_app_rx, h);
        if (trc != 0) {
            if (trc < 0) lht_log_kv(h, "[TLS!] ", pre_st, len, 0);
            lht_close_slot(h, (uint32_t)idx, 1);
            if (h->state_unlock) h->state_unlock();
            return;
        }
        lht_pump_slot(h, (uint32_t)idx);
    }
    if (h->state_unlock) h->state_unlock();
}

/* ========================= Server Lifecycle ============================== */

static LabHttpServer *lab_http_start(const S5CoreApi *api, LabGalState *gal, LabLutState *lut) {
    if (!api || !api->heap_alloc || !api->net_tcp_listen) return 0;
    LabHttpServer *h = (LabHttpServer *)api->heap_alloc((uint32_t)sizeof(LabHttpServer), 64u);
    if (!h) return 0;
    ltls_memset(h, 0u, (uint32_t)sizeof(*h));
    h->api         = api;
    h->gal         = gal;
    h->lut         = lut;
    h->listener_id = -1;
    h->lut_rx_slot = -1;
    h->dma_owner   = -1;
    h->rng_salt    = 0x20261202u ^ lht_now_ms();
    lab_tls_sess_cache_clear();
    for (uint32_t i = 0u; i < LAB_HTTP_MAX_CONNS; ++i) h->slots[i].conn_id = -1;

#ifndef S5_HOST_TEST
    /* Seed TLS/token DRBG with per-body eep_adj + SHM /dev/urandom entropy */
    ltls_rng_mix((const void *)(uintptr_t)0x062E0000u, 128u);
#endif
    lht_gen_auth_token(h, h->rng_salt ^ 0xA770E411u);

    int32_t lid = api->net_tcp_listen(LAB_HTTP_PORT, lht_on_accept, lht_on_event, h);
    if (lid < 0) {
        if (api->heap_free) api->heap_free(h);
        return 0;
    }
    h->listener_id = lid;
    h->running     = 1u;
    S5_API_LOG(api, "[lab] HTTPS :443 listening\n");
    return h;
}

static void lab_http_stop_ex(LabHttpServer **ph, int allow_wait) {
    if (!ph || !*ph) return;
    LabHttpServer *h = *ph;
    *ph = 0;
    h->running = 0u;
    lab_tls_sess_cache_clear();
    if (!allow_wait) {
        /* Strictly pure-RAM non-blocking teardown during S5_DEINIT_POWER_OFF (dram_sleep):
         * SD is already unmounted, CPU3/ICC may be down, and Core reclaims the heap slab
         * immediately in s5_heap_shutdown_poweroff(). ZERO FS/TCP/ICC/heap calls! */
        h->dma_owner        = -1;
        h->dma_inflight     = 0u;
        h->dma_len[0]       = 0u;
        h->dma_len[1]       = 0u;
        h->dma_fill_done[0] = 0u;
        h->dma_fill_done[1] = 0u;
        h->lut_rx_active    = 0u;
        h->lut_rx_slot      = -1;
        h->listener_id      = -1;
        for (uint32_t i = 0u; i < LAB_HTTP_MAX_CONNS; ++i) {
            h->slots[i].active    = 0u;
            h->slots[i].fd_open   = 0u;
            h->slots[i].tx_mode   = LAB_HTTP_TX_IDLE;
            h->slots[i].conn_id   = -1;
            h->slots[i].tls.state = LAB_TLS_ST_CLOSED;
        }
        return;
    }
    for (uint32_t i = 0u; i < LAB_HTTP_MAX_CONNS; ++i)
        lht_close_slot(h, i, 1);
    if (h->lut_rx_active) {
        lab_lut_cancel_upload(h->lut);
        h->lut_rx_active = 0u;
        h->lut_rx_slot   = -1;
    }
    /* If s5_net already went down (e.g. s5netd crash), CPU3 is no longer reading dma_buf[];
     * skip the 1.5s fence loop so we reclaim the ~3.4 MiB heap slab immediately. */
    if (h->dma_inflight && h->api && (!h->api->net_is_enabled || !h->api->net_is_enabled()))
        h->dma_inflight = 0u;
    /* Fence any in-flight CPU3 SEND_PHYS DMA before freeing dma_buf[] (up to 1.5s for slow 2.4G). */
    if (h->dma_inflight && h->api && h->api->net_poll) {
        for (uint32_t w = 0u; w < 300u && h->dma_inflight; ++w) {
            (void)h->api->net_poll();
#ifndef S5_HOST_TEST
            if (h->dma_inflight) {
                if (h->api->yield_ms) {
                    h->api->yield_ms(5u);
                } else {
                    uint32_t t0 = lht_now_ms();
                    if (t0 != 0u) {
                        for (uint32_t spin = 0u; spin < 50000u && (lht_now_ms() - t0) < 5u; ++spin) {
                            __asm__ volatile("" ::: "memory");
                        }
                    }
                }
            }
#endif
        }
    }
    if (h->listener_id >= 0 && h->api && h->api->net_tcp_unlisten) {
        (void)h->api->net_tcp_unlisten(h->listener_id);
        h->listener_id = -1;
    }
    if (!h->dma_inflight && h->api && h->api->heap_free)
        h->api->heap_free(h);
}

static void lab_http_stop(LabHttpServer **ph) {
    lab_http_stop_ex(ph, 1);
}

#endif /* S5_LAB_HTTP_H */
