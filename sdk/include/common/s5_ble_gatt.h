#ifndef S5_BLE_GATT_H
#define S5_BLE_GATT_H

/* ============================================================================
 * s5_ble_gatt.h — Reusable Zero-Heap BLE L2CAP + ATT/GATT Server
 *
 * Runs directly on top of Luminol's MT6630 raw HCI H4 bridge (`s5_bt_hci_send`
 * + `S5_BT_EV_HCI_RX`) without touching Panasonic's closed-source `mtkbt`.
 *
 * Capabilities:
 *   - HCI LE Connection Complete (0x3E/0x01), Disconnection Complete (0x05),
 *     HCI_LE_Read_Buffer_Size (0x0E/0x2002)
 *   - Full L2CAP CID 0x0004 (ATT) ACL fragmentation (TX) & reassembly (RX)
 *     so payloads > 20 B work over default 27-byte MT6630 LE ACL buffers
 *   - Complete unencrypted ATT/GATT Peripheral Server:
 *       Exchange MTU (0x02/0x03), Find Information (0x04/0x05),
 *       Read By Type (0x08/0x09), Read (0x0A/0x0B), Read Blob (0x0C/0x0D),
 *       Read By Group Type (0x10/0x11), Write Req (0x12/0x13),
 *       Write Cmd (0x52), Handle Value Notification (0x1B)
 * ============================================================================ */

#include <stdint.h>

#ifndef S5_GATT_MAX_CHARS
#define S5_GATT_MAX_CHARS          48u  /* LUMIX Lab: 44 characteristics */
#endif
#ifndef S5_GATT_MAX_ATTRS
#define S5_GATT_MAX_ATTRS          160u /* 7 + 1 + 44 x (2..3) */
#endif
#define S5_GATT_MAX_PDU            200u
#define S5_GATT_SERVER_MTU         185u
#define S5_GATT_DEFAULT_ACL_MTU    27u

/* Standard BLE Characteristic Properties */
#define S5_GATT_PROP_READ          0x02u
#define S5_GATT_PROP_WRITE_NR      0x04u
#define S5_GATT_PROP_WRITE         0x08u
#define S5_GATT_PROP_NOTIFY        0x10u
#define S5_GATT_PROP_INDICATE      0x20u

/* ATT Opcodes */
#define S5_ATT_OP_ERROR_RSP        0x01u
#define S5_ATT_OP_MTU_REQ          0x02u
#define S5_ATT_OP_MTU_RSP          0x03u
#define S5_ATT_OP_FIND_INFO_REQ    0x04u
#define S5_ATT_OP_FIND_INFO_RSP    0x05u
#define S5_ATT_OP_READ_TYPE_REQ    0x08u
#define S5_ATT_OP_READ_TYPE_RSP    0x09u
#define S5_ATT_OP_READ_REQ         0x0Au
#define S5_ATT_OP_READ_RSP         0x0Bu
#define S5_ATT_OP_READ_BLOB_REQ    0x0Cu
#define S5_ATT_OP_READ_BLOB_RSP    0x0Du
#define S5_ATT_OP_READ_GRP_REQ     0x10u
#define S5_ATT_OP_READ_GRP_RSP     0x11u
#define S5_ATT_OP_WRITE_REQ        0x12u
#define S5_ATT_OP_WRITE_RSP        0x13u
#define S5_ATT_OP_NOTIFY           0x1Bu
#define S5_ATT_OP_WRITE_CMD        0x52u

/* ATT Error Codes */
#define S5_ATT_ERR_INVALID_HANDLE  0x01u
#define S5_ATT_ERR_READ_NOT_PERM   0x02u
#define S5_ATT_ERR_WRITE_NOT_PERM  0x03u
#define S5_ATT_ERR_INVALID_PDU     0x04u
#define S5_ATT_ERR_REQ_NOT_SUPP    0x06u
#define S5_ATT_ERR_INVALID_OFFSET  0x07u
#define S5_ATT_ERR_ATTR_NOT_FOUND  0x0Au
#define S5_ATT_ERR_UNLIKELY        0x0Eu

/* GATT Attribute Kinds */
#define S5_GATTR_PRI_SVC_16        1u
#define S5_GATTR_PRI_SVC_128       2u
#define S5_GATTR_CHAR_DECL_16      3u
#define S5_GATTR_CHAR_DECL_128     4u
#define S5_GATTR_CHAR_VAL_16       5u
#define S5_GATTR_CHAR_VAL_128      6u
#define S5_GATTR_CCCD              7u

/* Lifecycle events */
#define S5_GATT_EV_CONNECTED       1u
#define S5_GATT_EV_DISCONNECTED    2u
#define S5_GATT_EV_MTU_CHANGED     3u
#define S5_GATT_EV_CONN_UPDATED    4u /* LE Connection Update Complete (arg = interval_1250us) */
#define S5_GATT_EV_CP_RSP          5u /* L2CAP Conn Param Update Response (arg: 0=OK, 1=Rej) */

/* L2CAP LE Signaling (CID 0x0005) Connection Parameter Update state */
#define S5_GATT_CP_IDLE            0u
#define S5_GATT_CP_REQUESTED       1u
#define S5_GATT_CP_ACCEPTED        2u
#define S5_GATT_CP_REJECTED        3u

typedef struct {
    uint16_t id;            /* Caller-assigned characteristic ID */
    uint8_t  props;         /* S5_GATT_PROP_* bitmask */
    uint8_t  pad;
    uint8_t  uuid128_le[16]; /* 128-bit UUID in BLE little-endian wire order */
} S5GattCharDef;

typedef struct {
    uint16_t handle;
    uint16_t end_group;     /* For PRI_SVC: last handle in service */
    uint16_t uuid16;        /* Standard 16-bit UUID (0x2800/0x2803/0x2902/0x2A00/0x1800...) */
    uint16_t char_idx;      /* Index into S5GattServer.chars[] */
    uint8_t  kind;          /* S5_GATTR_* */
    uint8_t  props;
    uint16_t val_handle;    /* For CHAR_DECL: handle of following value attr */
} S5GattAttr;

typedef int  (*s5_gatt_hci_tx_fn)(void *io_ctx, const uint8_t *pkt, uint32_t len);
typedef int  (*s5_gatt_read_cb)(void *user_ctx, uint16_t char_id, uint8_t *out, uint32_t cap);
typedef void (*s5_gatt_write_cb)(void *user_ctx, uint16_t char_id, const uint8_t *data,
                                 uint32_t len, int is_cmd);
typedef void (*s5_gatt_conn_cb)(void *user_ctx, uint32_t ev, uint32_t arg);

typedef struct {
    s5_gatt_hci_tx_fn hci_send;
    void             *io_ctx;
    s5_gatt_read_cb   on_read;
    s5_gatt_write_cb  on_write;
    s5_gatt_conn_cb   on_conn;
    void             *user_ctx;

    char              gap_name[24];
    uint8_t           svc_uuid128_le[16];
    S5GattCharDef     chars[S5_GATT_MAX_CHARS];
    uint16_t          char_val_handles[S5_GATT_MAX_CHARS];
    uint16_t          char_cccd[S5_GATT_MAX_CHARS];
    uint32_t          num_chars;

    S5GattAttr        attrs[S5_GATT_MAX_ATTRS];
    uint32_t          num_attrs;

    /* Live LE link state */
    uint8_t           connected;
    uint8_t           peer_addr_type;
    uint16_t          conn_handle;
    uint8_t           peer_addr[6];
    uint16_t          att_mtu;
    uint16_t          le_acl_mtu;
    uint8_t           le_acl_max_pkts;
    uint8_t           l2cap_sig_id;
    uint16_t          conn_interval;    /* Active LE interval (units of 1.25 ms) */
    uint16_t          conn_latency;     /* Active LE slave latency (events) */
    uint16_t          conn_timeout;     /* Active LE supervision timeout (units of 10 ms) */
    uint8_t           conn_param_state; /* S5_GATT_CP_* */
    uint8_t           pad0;

    /* L2CAP RX reassembly buffer */
    uint16_t          rx_cid;
    uint16_t          rx_expected;
    uint16_t          rx_got;
    uint16_t          pad1;
    uint8_t           rx_pdu[S5_GATT_MAX_PDU];

    /* Diagnostics */
    uint32_t          rx_att_pkts;
    uint32_t          tx_att_pkts;
    uint32_t          conn_count;
} S5GattServer;

/* ========================== Internal Helpers =============================== */

static inline uint16_t s5_gatt_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void s5_gatt_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void s5_gatt_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static inline void s5_gatt_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = v;
}

static inline int s5_gatt_memeq(const void *a, const void *b, uint32_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (uint32_t i = 0u; i < n; ++i) {
        if (pa[i] != pb[i]) return 0;
    }
    return 1;
}

/* ========================== Initialization & DB ============================ */

static inline void s5_gatt_add_attr(S5GattServer *g, uint16_t handle, uint16_t end_group,
                                    uint16_t uuid16, uint16_t char_idx, uint8_t kind,
                                    uint8_t props, uint16_t val_handle) {
    if (g->num_attrs >= S5_GATT_MAX_ATTRS) return;
    S5GattAttr *a = &g->attrs[g->num_attrs++];
    a->handle     = handle;
    a->end_group  = end_group;
    a->uuid16     = uuid16;
    a->char_idx   = char_idx;
    a->kind       = kind;
    a->props      = props;
    a->val_handle = val_handle;
}

static inline void s5_gatt_init(S5GattServer *g,
                                const char *gap_name,
                                const uint8_t svc_uuid128_le[16],
                                const S5GattCharDef *chars,
                                uint32_t num_chars,
                                s5_gatt_hci_tx_fn hci_send, void *io_ctx,
                                s5_gatt_read_cb on_read,
                                s5_gatt_write_cb on_write,
                                s5_gatt_conn_cb on_conn,
                                void *user_ctx) {
    s5_gatt_memset(g, 0u, (uint32_t)sizeof(*g));
    g->hci_send        = hci_send;
    g->io_ctx          = io_ctx;
    g->on_read         = on_read;
    g->on_write        = on_write;
    g->on_conn         = on_conn;
    g->user_ctx        = user_ctx;
    g->conn_handle     = 0xFFFFu;
    g->att_mtu         = 23u;
    g->le_acl_mtu      = S5_GATT_DEFAULT_ACL_MTU;
    g->le_acl_max_pkts = 4u;

    if (gap_name) {
        uint32_t i = 0u;
        while (i + 1u < sizeof(g->gap_name) && gap_name[i]) {
            g->gap_name[i] = gap_name[i];
            i++;
        }
        g->gap_name[i] = '\0';
    }
    s5_gatt_memcpy(g->svc_uuid128_le, svc_uuid128_le, 16u);

    if (num_chars > S5_GATT_MAX_CHARS) num_chars = S5_GATT_MAX_CHARS;
    g->num_chars = num_chars;
    for (uint32_t i = 0u; i < num_chars; ++i)
        g->chars[i] = chars[i];

    /* 1. Standard GAP Service (0x1800): handles 0x0001..0x0003 */
    s5_gatt_add_attr(g, 0x0001u, 0x0003u, 0x1800u, 0xFFFFu, S5_GATTR_PRI_SVC_16, 0u, 0u);
    s5_gatt_add_attr(g, 0x0002u, 0u,      0x2A00u, 0xFFFFu, S5_GATTR_CHAR_DECL_16, S5_GATT_PROP_READ, 0x0003u);
    s5_gatt_add_attr(g, 0x0003u, 0u,      0x2A00u, 0xFFFFu, S5_GATTR_CHAR_VAL_16, S5_GATT_PROP_READ, 0u);

    /* 2. Standard GATT Service (0x1801) with Service Changed (0x2A05): handles 0x0004..0x0007
     *    Helps iOS/Android invalidate cached LUMIX Sync GATT handles cleanly. */
    s5_gatt_add_attr(g, 0x0004u, 0x0007u, 0x1801u, 0xFFFFu, S5_GATTR_PRI_SVC_16, 0u, 0u);
    s5_gatt_add_attr(g, 0x0005u, 0u,      0x2A05u, 0xFFFFu, S5_GATTR_CHAR_DECL_16, S5_GATT_PROP_INDICATE, 0x0006u);
    s5_gatt_add_attr(g, 0x0006u, 0u,      0x2A05u, 0xFFFFu, S5_GATTR_CHAR_VAL_16, S5_GATT_PROP_INDICATE, 0u);
    s5_gatt_add_attr(g, 0x0007u, 0u,      0x2902u, 0xFFFFu, S5_GATTR_CCCD, S5_GATT_PROP_READ | S5_GATT_PROP_WRITE, 0u);

    /* 3. Primary 128-bit Vendor Service starting at 0x0010 */
    uint32_t svc_attr_idx = g->num_attrs;
    uint16_t h = 0x0010u;
    s5_gatt_add_attr(g, h, h, 0x2800u, 0xFFFFu, S5_GATTR_PRI_SVC_128, 0u, 0u);
    h++;

    for (uint32_t i = 0u; i < num_chars; ++i) {
        uint16_t decl_h = h++;
        uint16_t val_h  = h++;
        g->char_val_handles[i] = val_h;
        s5_gatt_add_attr(g, decl_h, 0u, 0x2803u, (uint16_t)i, S5_GATTR_CHAR_DECL_128,
                         g->chars[i].props, val_h);
        s5_gatt_add_attr(g, val_h, 0u, 0u, (uint16_t)i, S5_GATTR_CHAR_VAL_128,
                         g->chars[i].props, 0u);
        if (g->chars[i].props & (S5_GATT_PROP_NOTIFY | S5_GATT_PROP_INDICATE)) {
            uint16_t cccd_h = h++;
            s5_gatt_add_attr(g, cccd_h, 0u, 0x2902u, (uint16_t)i, S5_GATTR_CCCD,
                             S5_GATT_PROP_READ | S5_GATT_PROP_WRITE, 0u);
        }
    }
    if (svc_attr_idx < g->num_attrs)
        g->attrs[svc_attr_idx].end_group = (uint16_t)(h - 1u);
}

/* ========================== L2CAP / HCI ACL TX ============================= */

static __attribute__((noinline, unused)) int s5_gatt_send_l2cap(S5GattServer *g, uint16_t cid,
                                                                 const uint8_t *pdu, uint32_t len) {
    if (!g || !g->connected || !g->hci_send || !pdu || len == 0u || len > S5_GATT_MAX_PDU)
        return -1;

    uint8_t l2cap[4u + S5_GATT_MAX_PDU];
    s5_gatt_wr16(l2cap + 0u, (uint16_t)len);
    s5_gatt_wr16(l2cap + 2u, cid);
    s5_gatt_memcpy(l2cap + 4u, pdu, len);

    uint32_t total = 4u + len;
    uint32_t max_frag = g->le_acl_mtu;
    if (max_frag < 27u) max_frag = 27u;
    if (max_frag > 240u) max_frag = 240u;

    uint32_t off = 0u;
    while (off < total) {
        uint32_t chunk = total - off;
        if (chunk > max_frag) chunk = max_frag;

        /* Core Spec Vol 2 Part E 5.4.2: Host->Controller LE ACL PB=00 (first), PB=01 (cont) */
        uint16_t hfield = (uint16_t)((g->conn_handle & 0x0FFFu) | ((off == 0u) ? 0x0000u : 0x1000u));
        uint8_t hci[5u + 240u];
        hci[0] = 0x02u; /* H4 ACL Data */
        s5_gatt_wr16(hci + 1u, hfield);
        s5_gatt_wr16(hci + 3u, (uint16_t)chunk);
        s5_gatt_memcpy(hci + 5u, l2cap + off, chunk);

        if (g->hci_send(g->io_ctx, hci, 5u + chunk) < 0)
            return -1;
        off += chunk;
    }
    if (cid == 0x0004u) g->tx_att_pkts++;
    return 0;
}

static inline int s5_gatt_send_att(S5GattServer *g, const uint8_t *pdu, uint32_t len) {
    return s5_gatt_send_l2cap(g, 0x0004u, pdu, len);
}

/* Request low-power BLE connection parameters from Central (iOS/Android) via
 * L2CAP LE Signaling Channel (CID 0x0005), Connection Parameter Update Request (0x12).
 * Units: interval in 1.25 ms (0x0006..0x0C80), latency in events (0..499),
 *        supervision timeout in 10 ms (0x000A..0x0C80). */
static inline int s5_gatt_request_conn_params(S5GattServer *g,
                                              uint16_t interval_min_1250us,
                                              uint16_t interval_max_1250us,
                                              uint16_t slave_latency,
                                              uint16_t timeout_10ms) {
    if (!g || !g->connected || g->conn_handle == 0xFFFFu) return -1;
    if (interval_min_1250us < 0x0006u || interval_max_1250us > 0x0C80u ||
        interval_min_1250us > interval_max_1250us)
        return -2;
    if (slave_latency > 0x01F3u) return -2;
    if (timeout_10ms < 0x000Au || timeout_10ms > 0x0C80u) return -2;
    /* Core Spec Vol 3 Part C 9.3.12 / Apple Guidelines:
     * timeout_ms > (1 + latency) * interval_max_ms * 2
     * <=> 10 * timeout_10ms > (1 + latency) * (interval_max_1250us * 5 / 4) * 2
     * <=> 4 * timeout_10ms > (1 + latency) * interval_max_1250us */
    if ((uint32_t)timeout_10ms * 4u <= (uint32_t)(1u + slave_latency) * (uint32_t)interval_max_1250us)
        return -2;

    uint8_t id = (uint8_t)(g->l2cap_sig_id + 1u);
    if (id == 0u) id = 1u;
    g->l2cap_sig_id = id;

    uint8_t req[12];
    req[0] = 0x12u; /* L2CAP Connection Parameter Update Request */
    req[1] = id;
    s5_gatt_wr16(req + 2u, 8u);
    s5_gatt_wr16(req + 4u, interval_min_1250us);
    s5_gatt_wr16(req + 6u, interval_max_1250us);
    s5_gatt_wr16(req + 8u, slave_latency);
    s5_gatt_wr16(req + 10u, timeout_10ms);

    int rc = s5_gatt_send_l2cap(g, 0x0005u, req, (uint32_t)sizeof(req));
    if (rc == 0) g->conn_param_state = S5_GATT_CP_REQUESTED;
    return rc;
}

static inline void s5_gatt_send_err(S5GattServer *g, uint8_t req_op, uint16_t handle, uint8_t err) {
    uint8_t rsp[5];
    rsp[0] = S5_ATT_OP_ERROR_RSP;
    rsp[1] = req_op;
    s5_gatt_wr16(rsp + 2u, handle);
    rsp[4] = err;
    (void)s5_gatt_send_att(g, rsp, 5u);
}

/* Server-initiated ATT Handle Value Notification (0x1B).
 * Intentionally does NOT gate on CCCD 0x2902 == 0x0001 because LUMIX Lab only
 * calls local setCharacteristicNotification(ch, true) without writing 0x2902! */
static inline int s5_gatt_notify(S5GattServer *g, uint16_t char_id,
                                 const uint8_t *data, uint32_t len) {
    if (!g || !g->connected) return -1;
    uint16_t val_h = 0u;
    for (uint32_t i = 0u; i < g->num_chars; ++i) {
        if (g->chars[i].id == char_id) {
            val_h = g->char_val_handles[i];
            break;
        }
    }
    if (val_h == 0u || (len > 0u && !data)) return -1;
    uint32_t max_val = (g->att_mtu > 3u) ? ((uint32_t)g->att_mtu - 3u) : 20u;
    if (max_val > S5_GATT_MAX_PDU - 3u) max_val = S5_GATT_MAX_PDU - 3u;
    if (len > max_val) len = max_val;

    uint8_t pdu[S5_GATT_MAX_PDU];
    pdu[0] = S5_ATT_OP_NOTIFY;
    s5_gatt_wr16(pdu + 1u, val_h);
    if (data && len > 0u) s5_gatt_memcpy(pdu + 3u, data, len);
    return s5_gatt_send_att(g, pdu, 3u + len);
}

/* ========================== ATT Request Handlers =========================== */

static inline const S5GattAttr *s5_gatt_find_attr(const S5GattServer *g, uint16_t handle) {
    for (uint32_t i = 0u; i < g->num_attrs; ++i) {
        if (g->attrs[i].handle == handle) return &g->attrs[i];
    }
    return 0;
}

static inline uint32_t s5_gatt_read_attr_val(S5GattServer *g, const S5GattAttr *a,
                                             uint8_t *out, uint32_t cap) {
    if (a->kind == S5_GATTR_PRI_SVC_16) {
        if (cap < 2u) return 0u;
        s5_gatt_wr16(out, a->uuid16);
        return 2u;
    }
    if (a->kind == S5_GATTR_PRI_SVC_128) {
        if (cap < 16u) return 0u;
        s5_gatt_memcpy(out, g->svc_uuid128_le, 16u);
        return 16u;
    }
    if (a->kind == S5_GATTR_CHAR_DECL_16) {
        if (cap < 5u) return 0u;
        out[0] = a->props;
        s5_gatt_wr16(out + 1u, a->val_handle);
        s5_gatt_wr16(out + 3u, a->uuid16);
        return 5u;
    }
    if (a->kind == S5_GATTR_CHAR_DECL_128 && a->char_idx < g->num_chars) {
        if (cap < 19u) return 0u;
        out[0] = a->props;
        s5_gatt_wr16(out + 1u, a->val_handle);
        s5_gatt_memcpy(out + 3u, g->chars[a->char_idx].uuid128_le, 16u);
        return 19u;
    }
    if (a->kind == S5_GATTR_CHAR_VAL_16 && a->uuid16 == 0x2A00u) {
        uint32_t n = 0u;
        while (n < cap && g->gap_name[n]) {
            out[n] = (uint8_t)g->gap_name[n];
            n++;
        }
        return n;
    }
    if (a->kind == S5_GATTR_CCCD) {
        if (cap < 2u) return 0u;
        uint16_t v = (a->char_idx < g->num_chars) ? g->char_cccd[a->char_idx] : 0u;
        s5_gatt_wr16(out, v);
        return 2u;
    }
    if (a->kind == S5_GATTR_CHAR_VAL_128 && a->char_idx < g->num_chars && g->on_read) {
        int n = g->on_read(g->user_ctx, g->chars[a->char_idx].id, out, cap);
        if (n <= 0) return 0u;
        return ((uint32_t)n > cap) ? cap : (uint32_t)n;
    }
    return 0u;
}

static __attribute__((noinline, unused)) void s5_gatt_handle_read_grp(S5GattServer *g, const uint8_t *pdu, uint32_t len) {
    if (len < 7u) { s5_gatt_send_err(g, S5_ATT_OP_READ_GRP_REQ, 0u, S5_ATT_ERR_INVALID_PDU); return; }
    uint16_t start_h = s5_gatt_rd16(pdu + 1u);
    uint16_t end_h   = s5_gatt_rd16(pdu + 3u);
    uint16_t grp_u16 = (len == 7u) ? s5_gatt_rd16(pdu + 5u) : 0u;
    if (start_h == 0u || start_h > end_h) {
        s5_gatt_send_err(g, S5_ATT_OP_READ_GRP_REQ, start_h, S5_ATT_ERR_INVALID_HANDLE);
        return;
    }
    if (grp_u16 != 0x2800u) {
        s5_gatt_send_err(g, S5_ATT_OP_READ_GRP_REQ, start_h, S5_ATT_ERR_ATTR_NOT_FOUND);
        return;
    }

    uint8_t rsp[S5_GATT_MAX_PDU];
    uint32_t mtu = g->att_mtu;
    if (mtu > S5_GATT_MAX_PDU) mtu = S5_GATT_MAX_PDU;
    uint32_t pos = 2u;
    uint32_t item_len = 0u;

    for (uint32_t i = 0u; i < g->num_attrs; ++i) {
        const S5GattAttr *a = &g->attrs[i];
        if (a->handle < start_h || a->handle > end_h) continue;
        if (a->kind != S5_GATTR_PRI_SVC_16 && a->kind != S5_GATTR_PRI_SVC_128) continue;

        uint8_t val[20];
        uint32_t vlen = s5_gatt_read_attr_val(g, a, val, sizeof(val));
        uint32_t elen = 4u + vlen;
        if (item_len == 0u) item_len = elen;
        else if (elen != item_len) break; /* Must group equal-length entries */
        if (pos + elen > mtu) break;

        s5_gatt_wr16(rsp + pos + 0u, a->handle);
        s5_gatt_wr16(rsp + pos + 2u, a->end_group);
        s5_gatt_memcpy(rsp + pos + 4u, val, vlen);
        pos += elen;
    }
    if (item_len == 0u) {
        s5_gatt_send_err(g, S5_ATT_OP_READ_GRP_REQ, start_h, S5_ATT_ERR_ATTR_NOT_FOUND);
        return;
    }
    rsp[0] = S5_ATT_OP_READ_GRP_RSP;
    rsp[1] = (uint8_t)item_len;
    (void)s5_gatt_send_att(g, rsp, pos);
}

static __attribute__((noinline, unused)) void s5_gatt_handle_read_type(S5GattServer *g, const uint8_t *pdu, uint32_t len) {
    if (len != 7u && len != 21u) {
        s5_gatt_send_err(g, S5_ATT_OP_READ_TYPE_REQ, 0u, S5_ATT_ERR_INVALID_PDU);
        return;
    }
    uint16_t start_h = s5_gatt_rd16(pdu + 1u);
    uint16_t end_h   = s5_gatt_rd16(pdu + 3u);
    if (start_h == 0u || start_h > end_h) {
        s5_gatt_send_err(g, S5_ATT_OP_READ_TYPE_REQ, start_h, S5_ATT_ERR_INVALID_HANDLE);
        return;
    }
    int is_u16 = (len == 7u);
    uint16_t req_u16 = is_u16 ? s5_gatt_rd16(pdu + 5u) : 0u;
    const uint8_t *req_u128 = is_u16 ? 0 : (pdu + 5u);

    uint8_t rsp[S5_GATT_MAX_PDU];
    uint32_t mtu = g->att_mtu;
    if (mtu > S5_GATT_MAX_PDU) mtu = S5_GATT_MAX_PDU;
    uint32_t pos = 2u;
    uint32_t item_len = 0u;

    for (uint32_t i = 0u; i < g->num_attrs; ++i) {
        const S5GattAttr *a = &g->attrs[i];
        if (a->handle < start_h || a->handle > end_h) continue;

        int match = 0;
        if (is_u16) {
            if (req_u16 == 0x2803u && (a->kind == S5_GATTR_CHAR_DECL_16 || a->kind == S5_GATTR_CHAR_DECL_128))
                match = 1;
            else if (req_u16 == 0x2800u && (a->kind == S5_GATTR_PRI_SVC_16 || a->kind == S5_GATTR_PRI_SVC_128))
                match = 1;
            else if (req_u16 == 0x2902u && a->kind == S5_GATTR_CCCD)
                match = 1;
            else if (a->kind == S5_GATTR_CHAR_VAL_16 && a->uuid16 == req_u16) {
                if (a->char_idx < g->num_chars && (g->chars[a->char_idx].props & S5_GATT_PROP_READ) == 0u) {
                    if (item_len == 0u) {
                        s5_gatt_send_err(g, S5_ATT_OP_READ_TYPE_REQ, a->handle, S5_ATT_ERR_READ_NOT_PERM);
                        return;
                    }
                    continue;
                }
                match = 1;
            }
        } else if (a->kind == S5_GATTR_CHAR_VAL_128 && a->char_idx < g->num_chars) {
            if (s5_gatt_memeq(g->chars[a->char_idx].uuid128_le, req_u128, 16u)) {
                if ((g->chars[a->char_idx].props & S5_GATT_PROP_READ) == 0u) {
                    if (item_len == 0u) {
                        s5_gatt_send_err(g, S5_ATT_OP_READ_TYPE_REQ, a->handle, S5_ATT_ERR_READ_NOT_PERM);
                        return;
                    }
                    continue;
                }
                match = 1;
            }
        }
        if (!match) continue;

        uint8_t val[128];
        uint32_t vlen = s5_gatt_read_attr_val(g, a, val, sizeof(val));
        if (vlen + 4u > mtu) vlen = (mtu > 4u) ? (mtu - 4u) : 0u;
        uint32_t elen = 2u + vlen;
        if (item_len == 0u) item_len = elen;
        else if (elen != item_len) break;
        if (pos + elen > mtu) break;

        s5_gatt_wr16(rsp + pos, a->handle);
        s5_gatt_memcpy(rsp + pos + 2u, val, vlen);
        pos += elen;
    }
    if (item_len == 0u) {
        s5_gatt_send_err(g, S5_ATT_OP_READ_TYPE_REQ, start_h, S5_ATT_ERR_ATTR_NOT_FOUND);
        return;
    }
    rsp[0] = S5_ATT_OP_READ_TYPE_RSP;
    rsp[1] = (uint8_t)item_len;
    (void)s5_gatt_send_att(g, rsp, pos);
}

static __attribute__((noinline, unused)) void s5_gatt_handle_find_info(S5GattServer *g, const uint8_t *pdu, uint32_t len) {
    if (len < 5u) { s5_gatt_send_err(g, S5_ATT_OP_FIND_INFO_REQ, 0u, S5_ATT_ERR_INVALID_PDU); return; }
    uint16_t start_h = s5_gatt_rd16(pdu + 1u);
    uint16_t end_h   = s5_gatt_rd16(pdu + 3u);
    if (start_h == 0u || start_h > end_h) {
        s5_gatt_send_err(g, S5_ATT_OP_FIND_INFO_REQ, start_h, S5_ATT_ERR_INVALID_HANDLE);
        return;
    }

    uint8_t rsp[S5_GATT_MAX_PDU];
    uint32_t mtu = g->att_mtu;
    if (mtu > S5_GATT_MAX_PDU) mtu = S5_GATT_MAX_PDU;
    uint32_t pos = 2u;
    uint8_t fmt = 0u; /* 1 = 16-bit UUID (4B/entry), 2 = 128-bit UUID (18B/entry) */

    for (uint32_t i = 0u; i < g->num_attrs; ++i) {
        const S5GattAttr *a = &g->attrs[i];
        if (a->handle < start_h || a->handle > end_h) continue;

        uint8_t afmt = (a->kind == S5_GATTR_CHAR_VAL_128) ? 2u : 1u;
        uint32_t elen = (afmt == 2u) ? 18u : 4u;
        if (fmt == 0u) fmt = afmt;
        else if (afmt != fmt) break;
        if (pos + elen > mtu) break;

        s5_gatt_wr16(rsp + pos, a->handle);
        if (afmt == 2u) {
            s5_gatt_memcpy(rsp + pos + 2u, g->chars[a->char_idx].uuid128_le, 16u);
        } else {
            uint16_t u16 = a->uuid16;
            if (a->kind == S5_GATTR_PRI_SVC_16 || a->kind == S5_GATTR_PRI_SVC_128) u16 = 0x2800u;
            else if (a->kind == S5_GATTR_CHAR_DECL_16 || a->kind == S5_GATTR_CHAR_DECL_128) u16 = 0x2803u;
            s5_gatt_wr16(rsp + pos + 2u, u16);
        }
        pos += elen;
    }
    if (fmt == 0u) {
        s5_gatt_send_err(g, S5_ATT_OP_FIND_INFO_REQ, start_h, S5_ATT_ERR_ATTR_NOT_FOUND);
        return;
    }
    rsp[0] = S5_ATT_OP_FIND_INFO_RSP;
    rsp[1] = fmt;
    (void)s5_gatt_send_att(g, rsp, pos);
}

static __attribute__((noinline, unused)) void s5_gatt_handle_read(S5GattServer *g, uint8_t op, const uint8_t *pdu, uint32_t len) {
    uint32_t min_l = (op == S5_ATT_OP_READ_BLOB_REQ) ? 5u : 3u;
    if (len < min_l) { s5_gatt_send_err(g, op, 0u, S5_ATT_ERR_INVALID_PDU); return; }
    uint16_t handle = s5_gatt_rd16(pdu + 1u);
    uint16_t offset = (op == S5_ATT_OP_READ_BLOB_REQ) ? s5_gatt_rd16(pdu + 3u) : 0u;
    const S5GattAttr *a = s5_gatt_find_attr(g, handle);
    if (!a) { s5_gatt_send_err(g, op, handle, S5_ATT_ERR_INVALID_HANDLE); return; }
    if (a->kind == S5_GATTR_CHAR_VAL_128 && !(a->props & S5_GATT_PROP_READ)) {
        s5_gatt_send_err(g, op, handle, S5_ATT_ERR_READ_NOT_PERM);
        return;
    }

    uint8_t val[S5_GATT_MAX_PDU];
    uint32_t vlen = s5_gatt_read_attr_val(g, a, val, sizeof(val));
    if (offset > vlen) {
        s5_gatt_send_err(g, op, handle, S5_ATT_ERR_INVALID_OFFSET);
        return;
    }
    uint32_t rem = vlen - (uint32_t)offset;
    uint32_t max_chunk = (g->att_mtu > 1u) ? ((uint32_t)g->att_mtu - 1u) : 22u;
    if (max_chunk > S5_GATT_MAX_PDU - 1u) max_chunk = S5_GATT_MAX_PDU - 1u;
    if (rem > max_chunk) rem = max_chunk;

    uint8_t rsp[S5_GATT_MAX_PDU];
    rsp[0] = (op == S5_ATT_OP_READ_BLOB_REQ) ? S5_ATT_OP_READ_BLOB_RSP : S5_ATT_OP_READ_RSP;
    if (rem > 0u) s5_gatt_memcpy(rsp + 1u, val + offset, rem);
    (void)s5_gatt_send_att(g, rsp, 1u + rem);
}

static __attribute__((noinline, unused)) void s5_gatt_handle_write(S5GattServer *g, uint8_t op, const uint8_t *pdu, uint32_t len) {
    int is_cmd = (op == S5_ATT_OP_WRITE_CMD);
    if (len < 3u) {
        if (!is_cmd) s5_gatt_send_err(g, op, 0u, S5_ATT_ERR_INVALID_PDU);
        return;
    }
    uint16_t handle = s5_gatt_rd16(pdu + 1u);
    const S5GattAttr *a = s5_gatt_find_attr(g, handle);
    if (!a) {
        if (!is_cmd) s5_gatt_send_err(g, op, handle, S5_ATT_ERR_INVALID_HANDLE);
        return;
    }
    const uint8_t *wdata = pdu + 3u;
    uint32_t wlen = len - 3u;

    if (a->kind == S5_GATTR_CCCD) {
        if (a->char_idx < g->num_chars && wlen >= 2u)
            g->char_cccd[a->char_idx] = s5_gatt_rd16(wdata);
        if (!is_cmd) {
            uint8_t rsp[1] = { S5_ATT_OP_WRITE_RSP };
            (void)s5_gatt_send_att(g, rsp, 1u);
        }
        return;
    }
    if (a->kind != S5_GATTR_CHAR_VAL_128 || a->char_idx >= g->num_chars) {
        if (!is_cmd) s5_gatt_send_err(g, op, handle, S5_ATT_ERR_WRITE_NOT_PERM);
        return;
    }
    uint8_t req_prop = is_cmd ? S5_GATT_PROP_WRITE_NR : S5_GATT_PROP_WRITE;
    if (!(a->props & req_prop)) {
        if (!is_cmd) s5_gatt_send_err(g, op, handle, S5_ATT_ERR_WRITE_NOT_PERM);
        return;
    }

    if (g->on_write)
        g->on_write(g->user_ctx, g->chars[a->char_idx].id, wdata, wlen, is_cmd);

    if (!is_cmd) {
        uint8_t rsp[1] = { S5_ATT_OP_WRITE_RSP };
        (void)s5_gatt_send_att(g, rsp, 1u);
    }
}

static inline void s5_gatt_handle_att(S5GattServer *g, const uint8_t *pdu, uint32_t len) {
    if (len == 0u) return;
    g->rx_att_pkts++;
    uint8_t op = pdu[0];

    if (op == S5_ATT_OP_MTU_REQ) {
        if (len < 3u) { s5_gatt_send_err(g, op, 0u, S5_ATT_ERR_INVALID_PDU); return; }
        uint16_t cli_mtu = s5_gatt_rd16(pdu + 1u);
        uint16_t srv_mtu = S5_GATT_SERVER_MTU;
        uint16_t eff = (cli_mtu < srv_mtu) ? cli_mtu : srv_mtu;
        if (eff < 23u) eff = 23u;
        g->att_mtu = eff;
        uint8_t rsp[3] = { S5_ATT_OP_MTU_RSP, (uint8_t)(srv_mtu & 0xFFu), (uint8_t)(srv_mtu >> 8) };
        (void)s5_gatt_send_att(g, rsp, 3u);
        if (g->on_conn) g->on_conn(g->user_ctx, S5_GATT_EV_MTU_CHANGED, eff);
    } else if (op == S5_ATT_OP_READ_GRP_REQ) {
        s5_gatt_handle_read_grp(g, pdu, len);
    } else if (op == S5_ATT_OP_READ_TYPE_REQ) {
        s5_gatt_handle_read_type(g, pdu, len);
    } else if (op == S5_ATT_OP_FIND_INFO_REQ) {
        s5_gatt_handle_find_info(g, pdu, len);
    } else if (op == S5_ATT_OP_READ_REQ || op == S5_ATT_OP_READ_BLOB_REQ) {
        s5_gatt_handle_read(g, op, pdu, len);
    } else if (op == S5_ATT_OP_WRITE_REQ || op == S5_ATT_OP_WRITE_CMD) {
        s5_gatt_handle_write(g, op, pdu, len);
    } else {
        uint16_t h = (len >= 3u) ? s5_gatt_rd16(pdu + 1u) : 0u;
        s5_gatt_send_err(g, op, h, S5_ATT_ERR_REQ_NOT_SUPP);
    }
}

/* ========================== HCI H4 RX Entrypoint =========================== */

static inline void s5_gatt_on_hci_rx(S5GattServer *g, const uint8_t *pkt, uint32_t len) {
    if (!g || !pkt || len < 3u) return;
    uint8_t h4 = pkt[0];

    if (h4 == 0x04u) {
        /* HCI Event */
        uint8_t evt  = pkt[1];
        uint8_t elen = pkt[2];
        if (3u + (uint32_t)elen > len) return;
        const uint8_t *p = pkt + 3u;

        /* Command Complete (0x0E): capture HCI_LE_Read_Buffer_Size (0x2002) */
        if (evt == 0x0Eu && elen >= 7u) {
            uint16_t opc = s5_gatt_rd16(p + 1u);
            if (opc == 0x2002u && p[3] == 0x00u) {
                uint16_t mtu = s5_gatt_rd16(p + 4u);
                uint8_t pkts = p[6];
                if (mtu >= 27u && mtu <= 251u) g->le_acl_mtu = mtu;
                if (pkts > 0u) g->le_acl_max_pkts = pkts;
            }
            return;
        }
        /* LE Meta Event (0x3E), Subevent 0x01 (LE Connection Complete) */
        if (evt == 0x3Eu && elen >= 19u && p[0] == 0x01u) {
            if (p[1] == 0x00u) {
                if (g->connected) {
                    uint16_t old_h = g->conn_handle;
                    g->connected = 0u;
                    s5_gatt_memset(g->char_cccd, 0u, (uint32_t)sizeof(g->char_cccd));
                    if (g->on_conn) g->on_conn(g->user_ctx, S5_GATT_EV_DISCONNECTED, old_h);
                }
                g->conn_handle      = s5_gatt_rd16(p + 2u) & 0x0FFFu;
                g->peer_addr_type   = p[5];
                s5_gatt_memcpy(g->peer_addr, p + 6u, 6u);
                g->conn_interval    = s5_gatt_rd16(p + 12u);
                g->conn_latency     = s5_gatt_rd16(p + 14u);
                g->conn_timeout     = s5_gatt_rd16(p + 16u);
                g->conn_param_state = S5_GATT_CP_IDLE;
                g->connected        = 1u;
                g->att_mtu          = 23u;
                g->rx_expected      = 0u;
                g->rx_got           = 0u;
                g->conn_count++;
                if (g->on_conn) g->on_conn(g->user_ctx, S5_GATT_EV_CONNECTED, g->conn_handle);
            }
            return;
        }
        /* LE Meta Event (0x3E), Subevent 0x03 (LE Connection Update Complete) */
        if (evt == 0x3Eu && elen >= 10u && p[0] == 0x03u) {
            if (p[1] == 0x00u) {
                uint16_t hnd = s5_gatt_rd16(p + 2u) & 0x0FFFu;
                if (g->connected && hnd == g->conn_handle) {
                    g->conn_interval = s5_gatt_rd16(p + 4u);
                    g->conn_latency  = s5_gatt_rd16(p + 6u);
                    g->conn_timeout  = s5_gatt_rd16(p + 8u);
                    if (g->on_conn) g->on_conn(g->user_ctx, S5_GATT_EV_CONN_UPDATED, g->conn_interval);
                }
            }
            return;
        }
        /* LE Meta Event (0x3E), Subevent 0x05 (LE Long Term Key Request):
         * If phone holds an old LUMIX Sync bond for the same Public BD_ADDR, reply with
         * HCI_LE_Long_Term_Key_Request_Negative_Reply (0x201B) so the phone cleanly drops
         * the stale LTK instead of timing out the connection! */
        if (evt == 0x3Eu && elen >= 13u && p[0] == 0x05u) {
            uint16_t hnd = s5_gatt_rd16(p + 1u) & 0x0FFFu;
            if (g->hci_send) {
                uint8_t cmd[6];
                cmd[0] = 0x01u; /* HCI Command */
                cmd[1] = 0x1Bu; cmd[2] = 0x20u; /* 0x201B LE LTK Request Negative Reply */
                cmd[3] = 0x02u;
                cmd[4] = (uint8_t)(hnd & 0xFFu);
                cmd[5] = (uint8_t)((hnd >> 8) & 0xFFu);
                (void)g->hci_send(g->io_ctx, cmd, 6u);
            }
            return;
        }
        /* Disconnection Complete (0x05) */
        if (evt == 0x05u && elen >= 4u && p[0] == 0x00u) {
            uint16_t hnd = s5_gatt_rd16(p + 1u) & 0x0FFFu;
            uint8_t reason = p[3];
            if (g->connected && hnd == g->conn_handle) {
                g->connected        = 0u;
                g->conn_handle      = 0xFFFFu;
                g->att_mtu          = 23u;
                g->conn_interval    = 0u;
                g->conn_latency     = 0u;
                g->conn_timeout     = 0u;
                g->conn_param_state = S5_GATT_CP_IDLE;
                g->rx_expected      = 0u;
                g->rx_got           = 0u;
                s5_gatt_memset(g->char_cccd, 0u, sizeof(g->char_cccd));
                if (g->on_conn) g->on_conn(g->user_ctx, S5_GATT_EV_DISCONNECTED, reason);
            }
            return;
        }
        return;
    }

    if (h4 == 0x02u && len >= 5u) {
        /* HCI ACL Data RX -> reassemble L2CAP PDU */
        uint16_t hfield = s5_gatt_rd16(pkt + 1u);
        uint16_t hnd    = hfield & 0x0FFFu;
        uint8_t  pb     = (uint8_t)((hfield >> 12) & 0x03u);
        uint16_t dlen   = s5_gatt_rd16(pkt + 3u);
        if (!g->connected || hnd != g->conn_handle || 5u + (uint32_t)dlen > len) return;
        const uint8_t *pay = pkt + 5u;

        if (pb == 0x02u || pb == 0x00u) {
            if (dlen < 4u) {
                g->rx_expected = 0u;
                g->rx_got      = 0u;
                return;
            }
            uint16_t l2_len = s5_gatt_rd16(pay + 0u);
            uint16_t l2_cid = s5_gatt_rd16(pay + 2u);
            if (l2_len == 0u || l2_len > S5_GATT_MAX_PDU) {
                g->rx_expected = 0u;
                g->rx_got      = 0u;
                return;
            }
            uint32_t body = (uint32_t)dlen - 4u;
            if (body > l2_len) body = l2_len;
            g->rx_cid      = l2_cid;
            g->rx_expected = l2_len;
            g->rx_got      = (uint16_t)body;
            s5_gatt_memcpy(g->rx_pdu, pay + 4u, body);
        } else if (pb == 0x01u && g->rx_expected > 0u) {
            uint32_t rem = (uint32_t)g->rx_expected - (uint32_t)g->rx_got;
            uint32_t cpy = (dlen > rem) ? rem : dlen;
            s5_gatt_memcpy(g->rx_pdu + g->rx_got, pay, cpy);
            g->rx_got = (uint16_t)(g->rx_got + cpy);
        } else {
            return;
        }

        if (g->rx_expected > 0u && g->rx_got >= g->rx_expected) {
            uint16_t cid = g->rx_cid;
            uint16_t plen = g->rx_expected;
            g->rx_expected = 0u;
            g->rx_got      = 0u;
            if (cid == 0x0004u) {
                s5_gatt_handle_att(g, g->rx_pdu, plen);
            } else if (cid == 0x0005u && plen >= 6u && g->rx_pdu[0] == 0x13u) {
                /* L2CAP LE Signaling (CID 0x0005): Connection Parameter Update Response (0x13) */
                if (s5_gatt_rd16(g->rx_pdu + 2u) >= 2u && g->rx_pdu[1] == g->l2cap_sig_id &&
                    g->conn_param_state == S5_GATT_CP_REQUESTED) {
                    uint16_t res = s5_gatt_rd16(g->rx_pdu + 4u);
                    g->conn_param_state = (res == 0x0000u) ? S5_GATT_CP_ACCEPTED : S5_GATT_CP_REJECTED;
                    if (g->on_conn) g->on_conn(g->user_ctx, S5_GATT_EV_CP_RSP, res);
                }
            } else if (cid == 0x0006u && plen >= 1u) {
                /* L2CAP SMP (CID 0x0006): reject Pairing Request cleanly with Pairing Failed
                 * (0x05, reason 0x05 = Pairing Not Supported) instead of silently timing out! */
                if (g->rx_pdu[0] != 0x05u) {
                    uint8_t smp_fail[2] = { 0x05u, 0x05u };
                    (void)s5_gatt_send_l2cap(g, 0x0006u, smp_fail, 2u);
                }
            }
        }
    }
}

#endif /* S5_BLE_GATT_H */
