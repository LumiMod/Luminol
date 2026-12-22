#ifndef S5_SSH_PROTO_H
#define S5_SSH_PROTO_H

/* ============================================================================
 * LumiMod DC-S5 Ultra-Lean Zero-Crypto Direct Wire Protocol v2.0
 *
 * Replaces ~1,800 lines of SSH-2.0 crypto/KEX state machine with a blazing-fast
 * plaintext framed binary protocol (intended for WPA2 camera AP / LAN debug):
 *   - 0 ms handshake latency (AUTH + EXEC pipelined in a single TCP packet!)
 *   - 4,088 B max frame payload (8B hdr + 4088B = 4096B = 1 exact s5_net frame)
 *   - Up to 12 chunks (~49 KiB) pumped per RTOS poll tick with clean TX retry
 *   - Persistent multi-command TCP connections (zero reconnect overhead)
 *   - Constant-time token auth (5-fail lockout) + 30s auth / 300s idle timeout
 *   - Strict overflow-safe framing & 0 B crypto/RNG dependency
 * ============================================================================ */

#include <stdint.h>

#define S5_WIRE_MAGIC        0x3553u /* 'S','5' little-endian */
#define S5_WIRE_HDR_SIZE     8u
#define S5_WIRE_MAX_PAYLOAD  4088u   /* 8 + 4088 = 4096 = S5_NET_MAX_FRAME_PAYLOAD */
#define S5_WIRE_RX_BUF_CAP   (S5_WIRE_HDR_SIZE + S5_WIRE_MAX_PAYLOAD + 64u)
#define S5_WIRE_TX_BUF_CAP   (S5_WIRE_HDR_SIZE + S5_WIRE_MAX_PAYLOAD)
#define S5_WIRE_IO_CHUNK     4088u
#define S5_WIRE_MAX_FAILS    5u
#define S5_WIRE_AUTH_TIMEOUT 250u    /* ~5s @ 50Hz */
#define S5_WIRE_IDLE_TIMEOUT 15000u  /* ~300s @ 50Hz */

/* Frame types */
#define S5_FRM_AUTH          0x01u /* C->S: password; S->C: empty = OK */
#define S5_FRM_EXEC          0x02u /* C->S: command line ASCII */
#define S5_FRM_DATA          0x03u /* C->S: stdin chunk; S->C: stdout chunk */
#define S5_FRM_STDERR        0x04u /* S->C: stderr chunk */
#define S5_FRM_EOF           0x05u /* C->S: stdin EOF */
#define S5_FRM_EXIT          0x06u /* S->C: 4B LE uint32_t exit code */
#define S5_FRM_ERR           0x07u /* S->C: auth/protocol error text */

typedef enum {
    SSH_CMD_NONE = 0,
    SSH_CMD_GET_FILE,
    SSH_CMD_SEND_FILE,
    SSH_CMD_MEM_DUMP,
    SSH_CMD_REBOOT_PENDING,
    SSH_CMD_EXT_STREAM
} SshCmdMode;

struct SshServer;

typedef struct {
    void    *ctx;
    int    (*tcp_send)(void *ctx, int32_t conn_id, const void *data, uint32_t len);
    void   (*tcp_close)(void *ctx, int32_t conn_id);
    int    (*file_open)(void *ctx, const char *path, uint32_t write_mode, uint32_t *out_fd);
    int    (*file_read)(void *ctx, uint32_t fd, void *dst, uint32_t len, uint32_t *out_read);
    int    (*file_write)(void *ctx, uint32_t fd, const void *src, uint32_t len, uint32_t *out_written);
    int    (*file_close)(void *ctx, uint32_t fd);
    void   (*on_reboot)(void *ctx);
    void   (*log_str)(void *ctx, const char *msg);
    int    (*exec_ext)(void *ctx, struct SshServer *srv, const char *verb, const char *arg, int from_shell);
    void   (*ext_on_data)(void *ctx, struct SshServer *srv, const uint8_t *data, uint32_t len);
    void   (*ext_on_eof)(void *ctx, struct SshServer *srv);
    void   (*ext_on_abort)(void *ctx, struct SshServer *srv);
    void   (*yield_ms)(void *ctx, uint32_t ms);
} SshBackend;

typedef struct {
    uint8_t    active;
    uint8_t    authed;
    uint8_t    cmd_mode;
    uint8_t    file_open_flag;
    uint8_t    pending_eof;
    uint8_t    pending_exit_valid;
    uint8_t    pad[2];

    int32_t    conn_id;
    uint32_t   idle_ticks;
    uint32_t   pending_exit_code;

    uint8_t    rx_buf[S5_WIRE_RX_BUF_CAP];
    uint32_t   rx_len;
    uint8_t    tx_buf[S5_WIRE_TX_BUF_CAP];

    uint32_t   file_fd;
    uint32_t   file_bytes;
    uint32_t   file_crc;
    uint32_t   reboot_ticks;
    uint32_t   pending_len;

    const volatile uint8_t *mem_ptr;
    uint32_t   mem_off;
    uint32_t   mem_len;
} SshSession;

typedef struct SshServer {
    SshBackend backend;
    char       password[32];
    SshSession sess;
    uint32_t   total_sessions;
    uint32_t   cmd_count;
    uint32_t   auth_fails;
    uint32_t   auth_lockout_until_ms;
    uint8_t    auth_lockout_active;
    uint8_t    pad_lock[3];
    uint8_t    wire_io_chunk[S5_WIRE_IO_CHUNK];
    uint8_t    rx_pay[S5_WIRE_MAX_PAYLOAD];
    char       exec_cmd_buf[1024];
} SshServer;

static inline uint32_t ssh_now_ms(void) {
#ifdef S5_HOST_TEST
    static uint32_t s_host_ms = 1000u;
    return s_host_ms++;
#else
    return *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
#endif
}

/* ========================= TINY HELPERS (ZERO-LIBC) ====================== */

static uint32_t ssh_strlen(const char *s) {
    uint32_t n = 0u;
    while (s && s[n]) n++;
    return n;
}

static void ssh_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void ssh_memmove(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
}

static void ssh_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = v;
}

static int ssh_ct_eq(const uint8_t *a, const uint8_t *b, uint32_t n) {
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < n; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}

static int ssh_streq_buf(const uint8_t *buf, uint32_t len, const char *lit) {
    uint32_t n = ssh_strlen(lit);
    if (len != n) return 0;
    for (uint32_t i = 0u; i < n; ++i)
        if (buf[i] != (uint8_t)lit[i]) return 0;
    return 1;
}

static uint32_t ssh_rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ssh_wr32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t ssh_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len) {
    crc = ~crc;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= buf[i];
        for (uint32_t b = 0u; b < 8u; ++b)
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    }
    return ~crc;
}

static uint32_t ssh_fmt_u32(char *dst, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) { dst[0] = '0'; return 1u; }
    while (v > 0u) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    for (uint32_t i = 0u; i < n; ++i) dst[i] = tmp[n - 1u - i];
    return n;
}

static uint32_t ssh_fmt_hex8(char *dst, uint32_t v) {
    static const char H[] = "0123456789ABCDEF";
    for (int i = 0; i < 8; ++i) dst[i] = H[(v >> (28 - i * 4)) & 0xFu];
    return 8u;
}

/* ========================= FRAMED WIRE TX ================================ */

static void ssh_server_on_close(SshServer *srv, int32_t conn_id);

static void ssh_abort_session(SshServer *srv) {
    SshSession *s = &srv->sess;
    if (!s->active) return;
    int32_t cid = s->conn_id;
    /* Never trigger deferred reboot on forced abort / disable / plugin unload */
    if (s->cmd_mode == SSH_CMD_REBOOT_PENDING)
        s->cmd_mode = SSH_CMD_NONE;
    s->pending_exit_valid = 0u;
    srv->backend.tcp_close(srv->backend.ctx, cid);
    ssh_server_on_close(srv, cid);
}

static int wire_send_frame(SshServer *srv, uint8_t type, const void *data, uint32_t len) {
    SshSession *s = &srv->sess;
    if (!s->active || len > S5_WIRE_MAX_PAYLOAD) return -1;
    uint8_t *out = s->tx_buf;
    out[0] = (uint8_t)(S5_WIRE_MAGIC & 0xFFu);
    out[1] = (uint8_t)(S5_WIRE_MAGIC >> 8);
    out[2] = type;
    out[3] = 0u;
    ssh_wr32le(out + 4, len);
    if (len > 0u && data) ssh_memcpy(out + S5_WIRE_HDR_SIZE, data, len);
    uint32_t total = S5_WIRE_HDR_SIZE + len;
    int rc = srv->backend.tcp_send(srv->backend.ctx, s->conn_id, out, total);
    if (rc == (int)total) return 0;
    if (rc == -3) return -3; /* S5_NET_ERR_FULL -> caller retries next tick */
    ssh_abort_session(srv);
    return -1;
}

static int ssh_send_chan_data(SshServer *srv, const void *data, uint32_t len, int is_stderr) {
    if (!srv->sess.active || len == 0u) return 0;
    uint8_t ftype = is_stderr ? S5_FRM_STDERR : S5_FRM_DATA;
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0u) {
        uint32_t chunk = (len > S5_WIRE_MAX_PAYLOAD) ? S5_WIRE_MAX_PAYLOAD : len;
        int rc = wire_send_frame(srv, ftype, p, chunk);
        if (rc == -3) {
            /* Bounded sleep backoff so CPU3 s5netd can drain the 56 KiB SHM TX ring over Wi-Fi */
            for (uint32_t tries = 0u; tries < 250u && rc == -3 && srv->sess.active; ++tries) {
                if (srv->backend.yield_ms) {
                    srv->backend.yield_ms(srv->backend.ctx, 2u);
                } else {
#ifndef S5_HOST_TEST
                    __asm__ volatile("yield" ::: "memory");
#endif
                }
                rc = wire_send_frame(srv, ftype, p, chunk);
            }
            if (rc == -3 && srv->sess.active) {
                /* Never silently drop output and later emit EXIT(0) */
                ssh_abort_session(srv);
                return -1;
            }
        }
        if (rc != 0) return rc;
        p += chunk;
        len -= chunk;
    }
    return 0;
}

static void ssh_send_chan_str(SshServer *srv, const char *str, int is_stderr) {
    (void)ssh_send_chan_data(srv, str, ssh_strlen(str), is_stderr);
}

static void ssh_finish_channel(SshServer *srv, uint32_t exit_code) {
    SshSession *s = &srv->sess;
    if (!s->active) return;
    if (s->file_open_flag) {
        (void)srv->backend.file_close(srv->backend.ctx, s->file_fd);
        s->file_open_flag = 0u;
    }
    if (s->cmd_mode == SSH_CMD_EXT_STREAM) {
        s->cmd_mode = SSH_CMD_NONE;
        if (srv->backend.ext_on_abort)
            srv->backend.ext_on_abort(srv->backend.ctx, srv);
    }
    if (s->cmd_mode != SSH_CMD_REBOOT_PENDING)
        s->cmd_mode = SSH_CMD_NONE;
    s->pending_len = 0u;
    s->pending_eof = 0u;
    s->mem_ptr = 0;
    uint8_t eb[4];
    ssh_wr32le(eb, exit_code);
    if (wire_send_frame(srv, S5_FRM_EXIT, eb, 4u) == -3) {
        s->pending_exit_valid = 1u;
        s->pending_exit_code  = exit_code;
    } else {
        s->pending_exit_valid = 0u;
    }
}

static inline void ssh_start_mem_stream(SshServer *srv, const volatile uint8_t *ptr, uint32_t len) {
    SshSession *s = &srv->sess;
    s->mem_ptr     = ptr;
    s->mem_off     = 0u;
    s->mem_len     = len;
    s->pending_len = 0u;
    s->pending_eof = 0u;
    s->cmd_mode    = SSH_CMD_MEM_DUMP;
}

/* ========================= COMMAND DISPATCH & STREAMING ================== */

static void ssh_exec_command(SshServer *srv, const char *cmdline) {
    SshSession *s = &srv->sess;
    srv->cmd_count++;

    while (*cmdline == ' ' || *cmdline == '\t') cmdline++;
    char verb[24];
    uint32_t vn = 0u;
    while (cmdline[vn] && cmdline[vn] != ' ' && cmdline[vn] != '\t' &&
           cmdline[vn] != '\r' && cmdline[vn] != '\n' && vn + 1u < sizeof(verb)) {
        verb[vn] = cmdline[vn];
        vn++;
    }
    verb[vn] = '\0';
    const char *arg = cmdline + vn;
    while (*arg == ' ' || *arg == '\t') arg++;

    /* Clean any previous file handle or external stream */
    if (s->file_open_flag) {
        (void)srv->backend.file_close(srv->backend.ctx, s->file_fd);
        s->file_open_flag = 0u;
    }
    if (s->cmd_mode == SSH_CMD_EXT_STREAM) {
        s->cmd_mode = SSH_CMD_NONE;
        if (srv->backend.ext_on_abort)
            srv->backend.ext_on_abort(srv->backend.ctx, srv);
    }
    s->pending_len = 0u;
    s->pending_eof = 0u;

    char path[96];
    uint32_t pn = 0u;
    int path_too_long = 0;
    while (arg[pn] && arg[pn] != '\r' && arg[pn] != '\n') {
        if (pn + 1u >= sizeof(path)) { path_too_long = 1; break; }
        path[pn] = arg[pn];
        pn++;
    }
    while (pn > 0u && (path[pn - 1u] == ' ' || path[pn - 1u] == '\t')) pn--;
    path[pn] = '\0';

    if (ssh_streq_buf((const uint8_t *)verb, vn, "reboot")) {
        ssh_send_chan_str(srv, "OK rebooting camera...\n", 0);
        s->cmd_mode = SSH_CMD_REBOOT_PENDING;
        s->reboot_ticks = 3u;
        ssh_finish_channel(srv, 0u);
    } else if (ssh_streq_buf((const uint8_t *)verb, vn, "get_file")) {
        if (pn == 0u || path_too_long) {
            ssh_send_chan_str(srv, "ERR usage: get_file A:\\FILE.EXT (FAT32 8.3)\n", 1);
            ssh_finish_channel(srv, 1u);
            return;
        }
        uint32_t fd = 0u;
        if (srv->backend.file_open(srv->backend.ctx, path, 0u, &fd) != 0) {
            ssh_send_chan_str(srv, "ERR open failed (check FAT32 8.3 path & SD card)\n", 1);
            ssh_finish_channel(srv, 1u);
            return;
        }
        s->file_fd = fd;
        s->file_open_flag = 1u;
        s->file_bytes = 0u;
        s->file_crc = 0u;
        s->cmd_mode = SSH_CMD_GET_FILE;
    } else if (ssh_streq_buf((const uint8_t *)verb, vn, "send_file")) {
        if (pn == 0u || path_too_long) {
            ssh_send_chan_str(srv, "ERR usage: send_file A:\\FILE.EXT (FAT32 8.3)\n", 1);
            ssh_finish_channel(srv, 1u);
            return;
        }
        uint32_t fd = 0u;
        if (srv->backend.file_open(srv->backend.ctx, path, 1u, &fd) != 0) {
            ssh_send_chan_str(srv, "ERR create failed (check FAT32 8.3 path & SD card)\n", 1);
            ssh_finish_channel(srv, 1u);
            return;
        }
        s->file_fd = fd;
        s->file_open_flag = 1u;
        s->file_bytes = 0u;
        s->file_crc = 0u;
        s->cmd_mode = SSH_CMD_SEND_FILE;
    } else if (srv->backend.exec_ext &&
               srv->backend.exec_ext(srv->backend.ctx, srv, (vn == 0u) ? "help" : verb, arg, 0)) {
        return;
    } else if (ssh_streq_buf((const uint8_t *)verb, vn, "status")) {
        char msg[96];
        uint32_t p = 0u;
        const char *hdr = "LumiMod S5 Wire v2.0 sessions=";
        while (*hdr) msg[p++] = *hdr++;
        p += ssh_fmt_u32(msg + p, srv->total_sessions);
        const char *c2 = " cmds=";
        while (*c2) msg[p++] = *c2++;
        p += ssh_fmt_u32(msg + p, srv->cmd_count);
        msg[p++] = '\n'; msg[p] = '\0';
        ssh_send_chan_str(srv, msg, 0);
        ssh_finish_channel(srv, 0u);
    } else {
        ssh_send_chan_str(srv, "ERR unknown command (try: help)\n", 1);
        ssh_finish_channel(srv, 127u);
    }
}

/* Pump up to 12 x 4,088 B (~49 KiB) per tick with clean TX backpressure retry */
static void ssh_server_tick(SshServer *srv) {
    SshSession *s = &srv->sess;
    if (!s->active) return;

    s->idle_ticks++;
    uint32_t limit = s->authed ? S5_WIRE_IDLE_TIMEOUT : S5_WIRE_AUTH_TIMEOUT;
    if (s->cmd_mode != SSH_CMD_REBOOT_PENDING && s->idle_ticks > limit) {
        ssh_abort_session(srv);
        return;
    }

    if (s->pending_exit_valid) {
        uint8_t eb[4];
        ssh_wr32le(eb, s->pending_exit_code);
        int erc = wire_send_frame(srv, S5_FRM_EXIT, eb, 4u);
        if (erc == -3) return;
        s->pending_exit_valid = 0u;
        if (erc != 0) return;
        s->idle_ticks = 0u;
    }

    if (s->cmd_mode == SSH_CMD_GET_FILE && s->file_open_flag) {
        for (int iter = 0; iter < 12; ++iter) {
            if (s->pending_len > 0u) {
                int src = wire_send_frame(srv, S5_FRM_DATA, srv->wire_io_chunk, s->pending_len);
                if (src == -3) break;
                if (src != 0) return;
                s->file_bytes += s->pending_len;
                s->pending_len = 0u;
                s->idle_ticks = 0u;
                if (s->pending_eof) {
                    s->pending_eof = 0u;
                    ssh_finish_channel(srv, 0u);
                    return;
                }
                continue;
            }
            uint32_t got = 0u;
            int rc = srv->backend.file_read(srv->backend.ctx, s->file_fd,
                                            srv->wire_io_chunk, sizeof(srv->wire_io_chunk), &got);
            if (rc != 0) {
                ssh_send_chan_str(srv, "ERR read failed\n", 1);
                ssh_finish_channel(srv, 1u);
                return;
            }
            if (got > 0u) {
                int src = wire_send_frame(srv, S5_FRM_DATA, srv->wire_io_chunk, got);
                if (src == -3) {
                    s->pending_len = got;
                    s->pending_eof = (got < sizeof(srv->wire_io_chunk)) ? 1u : 0u;
                    break;
                }
                if (src != 0) return;
                s->file_bytes += got;
                s->idle_ticks = 0u;
            }
            if (got < sizeof(srv->wire_io_chunk)) {
                ssh_finish_channel(srv, 0u);
                return;
            }
        }
    } else if (s->cmd_mode == SSH_CMD_MEM_DUMP && s->mem_ptr) {
        for (int iter = 0; iter < 12; ++iter) {
            if (s->pending_len > 0u) {
                int src = wire_send_frame(srv, S5_FRM_DATA, srv->wire_io_chunk, s->pending_len);
                if (src == -3) break;
                if (src != 0) return;
                s->mem_off += s->pending_len;
                s->pending_len = 0u;
                s->idle_ticks = 0u;
                if (s->mem_off >= s->mem_len) {
                    s->cmd_mode = SSH_CMD_NONE;
                    ssh_finish_channel(srv, 0u);
                    return;
                }
                continue;
            }
            if (s->mem_off >= s->mem_len) {
                s->cmd_mode = SSH_CMD_NONE;
                ssh_finish_channel(srv, 0u);
                return;
            }
            uint32_t rem = s->mem_len - s->mem_off;
            uint32_t req = (rem > sizeof(srv->wire_io_chunk)) ? (uint32_t)sizeof(srv->wire_io_chunk) : rem;
            for (uint32_t i = 0u; i < req; ++i) srv->wire_io_chunk[i] = s->mem_ptr[s->mem_off + i];
            int src = wire_send_frame(srv, S5_FRM_DATA, srv->wire_io_chunk, req);
            if (src == -3) {
                s->pending_len = req;
                break;
            }
            if (src != 0) return;
            s->mem_off += req;
            s->idle_ticks = 0u;
            if (s->mem_off >= s->mem_len) {
                s->cmd_mode = SSH_CMD_NONE;
                ssh_finish_channel(srv, 0u);
                return;
            }
        }
    } else if (s->cmd_mode == SSH_CMD_REBOOT_PENDING) {
        if (s->reboot_ticks > 0u) {
            s->reboot_ticks--;
            if (s->reboot_ticks == 0u) {
                s->cmd_mode = SSH_CMD_NONE;
                if (srv->backend.on_reboot)
                    srv->backend.on_reboot(srv->backend.ctx);
            }
        }
    }
}

/* ========================= FRAME DISPATCHER ============================== */

static void wire_handle_frame(SshServer *srv, uint8_t type, const uint8_t *pay, uint32_t len) {
    SshSession *s = &srv->sess;

    if (type == S5_FRM_AUTH) {
        uint32_t raw_ms = ssh_now_ms();
        uint32_t now_ms = (raw_ms != 0u) ? raw_ms : 1u;
        if (srv->auth_lockout_active) {
            if ((int32_t)(now_ms - srv->auth_lockout_until_ms) < 0) {
                const char *m = "ERR auth locked out, retry later\n";
                (void)wire_send_frame(srv, S5_FRM_ERR, m, ssh_strlen(m));
                ssh_abort_session(srv);
                return;
            }
            srv->auth_lockout_active = 0u;
        }
        uint32_t exp_len = ssh_strlen(srv->password);
        uint8_t pad_in[32], pad_exp[32];
        ssh_memset(pad_in, 0u, sizeof(pad_in));
        ssh_memset(pad_exp, 0u, sizeof(pad_exp));
        uint32_t cpy = (len < sizeof(pad_in)) ? len : (uint32_t)sizeof(pad_in);
        ssh_memcpy(pad_in, pay, cpy);
        ssh_memcpy(pad_exp, srv->password, exp_len);
        int ok = ssh_ct_eq(pad_in, pad_exp, sizeof(pad_exp)) && (len == exp_len) && (exp_len > 0u);
        ssh_memset(pad_in, 0u, sizeof(pad_in));
        ssh_memset(pad_exp, 0u, sizeof(pad_exp));
        if (ok) {
            s->authed = 1u;
            srv->auth_fails = 0u;
            srv->auth_lockout_active = 0u;
            (void)wire_send_frame(srv, S5_FRM_AUTH, 0, 0u);
            if (srv->backend.log_str) srv->backend.log_str(srv->backend.ctx, "[net] auth ok\n");
        } else {
            srv->auth_fails++;
            const char *m = "ERR bad token\n";
            (void)wire_send_frame(srv, S5_FRM_ERR, m, ssh_strlen(m));
            if (srv->auth_fails >= S5_WIRE_MAX_FAILS) {
                /* Global cross-session wall-clock lockout: 30s after 5 fails, 120s after 10+ fails */
                uint32_t dur_ms = (srv->auth_fails >= (S5_WIRE_MAX_FAILS * 2u)) ? 120000u : 30000u;
                srv->auth_lockout_until_ms = now_ms + dur_ms;
                srv->auth_lockout_active = 1u;
                ssh_abort_session(srv);
            }
        }
        return;
    }

    if (!s->authed) {
        const char *m = "ERR auth required\n";
        (void)wire_send_frame(srv, S5_FRM_ERR, m, ssh_strlen(m));
        ssh_abort_session(srv);
        return;
    }

    if (type == S5_FRM_EXEC) {
        if (len >= sizeof(srv->exec_cmd_buf)) {
            ssh_send_chan_str(srv, "ERR command too long\n", 1);
            ssh_finish_channel(srv, 1u);
            return;
        }
        ssh_memcpy(srv->exec_cmd_buf, pay, len);
        srv->exec_cmd_buf[len] = '\0';
        ssh_exec_command(srv, srv->exec_cmd_buf);
        ssh_server_tick(srv);
    } else if (type == S5_FRM_DATA && s->cmd_mode == SSH_CMD_SEND_FILE && s->file_open_flag) {
        uint32_t wn = 0u;
        if (srv->backend.file_write(srv->backend.ctx, s->file_fd, pay, len, &wn) != 0 || wn != len) {
            ssh_send_chan_str(srv, "ERR write failed\n", 1);
            ssh_finish_channel(srv, 1u);
            return;
        }
        s->file_bytes += wn;
        s->file_crc = ssh_crc32_update(s->file_crc, pay, wn);
    } else if (type == S5_FRM_EOF && s->cmd_mode == SSH_CMD_SEND_FILE && s->file_open_flag) {
        (void)srv->backend.file_close(srv->backend.ctx, s->file_fd);
        s->file_open_flag = 0u;
        char okm[80];
        uint32_t p = 0u;
        const char *a = "OK "; while (*a) okm[p++] = *a++;
        p += ssh_fmt_u32(okm + p, s->file_bytes);
        const char *b = " bytes crc32=0x"; while (*b) okm[p++] = *b++;
        p += ssh_fmt_hex8(okm + p, s->file_crc);
        okm[p++] = '\n'; okm[p] = '\0';
        ssh_send_chan_str(srv, okm, 0);
        ssh_finish_channel(srv, 0u);
    } else if (type == S5_FRM_DATA && s->cmd_mode == SSH_CMD_EXT_STREAM && srv->backend.ext_on_data) {
        srv->backend.ext_on_data(srv->backend.ctx, srv, pay, len);
    } else if (type == S5_FRM_EOF && s->cmd_mode == SSH_CMD_EXT_STREAM && srv->backend.ext_on_eof) {
        srv->backend.ext_on_eof(srv->backend.ctx, srv);
    }
}

/* ========================= PUBLIC SERVER LIFECYCLE ======================= */

static void ssh_server_init(SshServer *srv, const SshBackend *be, const char *password) {
    ssh_memset(srv, 0u, (uint32_t)sizeof(*srv));
    srv->backend = *be;
    uint32_t pl = ssh_strlen(password);
    if (pl >= sizeof(srv->password)) pl = (uint32_t)sizeof(srv->password) - 1u;
    ssh_memcpy(srv->password, password, pl);
    srv->password[pl] = '\0';
}

static void ssh_server_on_accept(SshServer *srv, int32_t conn_id) {
    SshSession *s = &srv->sess;
    if (s->active) {
        srv->backend.tcp_close(srv->backend.ctx, conn_id);
        return;
    }
    ssh_memset(s, 0u, (uint32_t)sizeof(*s));
    s->active  = 1u;
    s->conn_id = conn_id;
    srv->total_sessions++;
}

static void ssh_server_on_close(SshServer *srv, int32_t conn_id) {
    SshSession *s = &srv->sess;
    if (!s->active || s->conn_id != conn_id) return;
    if (s->file_open_flag) {
        (void)srv->backend.file_close(srv->backend.ctx, s->file_fd);
        s->file_open_flag = 0u;
    }
    if (s->cmd_mode == SSH_CMD_EXT_STREAM) {
        s->cmd_mode = SSH_CMD_NONE;
        if (srv->backend.ext_on_abort)
            srv->backend.ext_on_abort(srv->backend.ctx, srv);
    }
    if (s->cmd_mode == SSH_CMD_REBOOT_PENDING && srv->backend.on_reboot) {
        s->cmd_mode = SSH_CMD_NONE;
        s->active = 0u;
        srv->backend.on_reboot(srv->backend.ctx);
        return;
    }
    s->active = 0u;
    s->authed = 0u;
}

static void ssh_server_on_data(SshServer *srv, int32_t conn_id, const uint8_t *data, uint32_t len) {
    SshSession *s = &srv->sess;
    if (!s->active || s->conn_id != conn_id) return;
    s->idle_ticks = 0u;

    while (len > 0u && s->active) {
        uint32_t space = S5_WIRE_RX_BUF_CAP - s->rx_len;
        if (space == 0u) {
            ssh_abort_session(srv);
            return;
        }
        uint32_t take = (len < space) ? len : space;
        ssh_memcpy(s->rx_buf + s->rx_len, data, take);
        s->rx_len += take;
        data += take;
        len  -= take;

        while (s->active && s->rx_len >= S5_WIRE_HDR_SIZE) {
            uint16_t magic = (uint16_t)s->rx_buf[0] | ((uint16_t)s->rx_buf[1] << 8);
            uint8_t  ftype = s->rx_buf[2];
            uint32_t plen  = ssh_rd32le(s->rx_buf + 4);
            /* Overflow-safe strict frame validation */
            if (magic != S5_WIRE_MAGIC || plen > S5_WIRE_MAX_PAYLOAD) {
                ssh_abort_session(srv);
                return;
            }
            uint32_t total = S5_WIRE_HDR_SIZE + plen;
            if (s->rx_len < total) break;

            if (plen > 0u) ssh_memcpy(srv->rx_pay, s->rx_buf + S5_WIRE_HDR_SIZE, plen);

            uint32_t rem = s->rx_len - total;
            if (rem > 0u) ssh_memmove(s->rx_buf, s->rx_buf + total, rem);
            s->rx_len = rem;

            wire_handle_frame(srv, ftype, srv->rx_pay, plen);
        }
    }
}

#endif /* S5_SSH_PROTO_H */
