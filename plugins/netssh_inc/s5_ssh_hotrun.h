#ifndef S5_SSH_HOTRUN_H
#define S5_SSH_HOTRUN_H

/* ============================================================================
 * LumiMod DC-S5 Zero-Reboot Hot-Run & Live Module Suite (Core s5_ssh_core)
 *
 *   Layer 1 (CPU3 Linux):
 *     c3_sh <cmd> / c3 <cmd>  - Run /bin/bash -c on CPU3 Linux via s5netd ICC
 *
 *   Layer 2 (CPU0 RTOS):
 *     mod_list                - Inspect live S5PluginLedger slots & arena usage
 *     mod_unload <name>       - Hot-unload any .s5p plugin cleanly
 *     mod_reload <name>       - Hot-reload plugin from A:\MODS\ (fallback B:\)
 *     mod_push <name>         - Stream .s5p via stdin directly into RAM & hot-load
 *     hotrun [arg]            - Stream S5P3 (FLAG_HOTRUN) snippet, execute once in
 *                               RWX arena RAM, return output+rc, zero & free (0 SD!)
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "s5_ssh_proto.h"

#define SSH_HR_MODE_NONE        0u
#define SSH_HR_MODE_C3          1u
#define SSH_HR_MODE_MOD_PUSH    2u
#define SSH_HR_MODE_HOTRUN      3u
#define SSH_HR_MODE_PEND_UNLOAD 4u
#define SSH_HR_MODE_PEND_RELOAD 5u
#define SSH_HR_MODE_PEND_PUSH   6u
#define SSH_HR_MODE_PEND_HOTRUN 7u

#define SSH_MOD_PUSH_MAX     (256u * 1024u) /* 256 KiB max .s5p RAM staging */
#define SSH_HOTRUN_BIN_MAX   (64u * 1024u)  /* 64 KiB max one-shot S5P3 snippet */
#define SSH_HOTRUN_OUT_CAP   4096u          /* 4 KiB captured output buffer */

typedef struct {
    uint8_t    mode;
    uint8_t    overflow;
    uint8_t    from_shell;
    uint8_t    pad;
    uint32_t   c3_seq;
    SshServer *c3_srv;
    uint8_t   *buf;
    uint32_t   len;
    uint32_t   cap;
    char       name[S5_PLUGIN_NAME_MAX];
    char       arg[128];
} SshHotRunState;

static SshHotRunState s_hr;
static volatile uint32_t s_hr_poll_busy = 0u;

static int hr_same_session_cmd(const SshServer *srv, int32_t orig_cid, uint32_t orig_sess, uint32_t orig_cmd) {
    return (srv && srv->sess.active && srv->sess.authed &&
            srv->sess.conn_id == orig_cid &&
            srv->total_sessions == orig_sess &&
            srv->cmd_count == orig_cmd) ? 1 : 0;
}

static int hr_normalize_mod_name(const char *in, char *out, uint32_t cap) {
    if (!in || !in[0] || !out || cap < 8u) return 0;
    uint32_t n = 0u;
    int has_dot = 0;
    while (in[n]) {
        char c = in[n];
        if (c == '/' || c == '\\' || c == ':' || c == ' ' || c == '\t' || c == '\r' || c == '\n')
            return 0;
        if (c == '.') has_dot = 1;
        if (n + 1u >= cap || n + 1u >= S5_PLUGIN_NAME_MAX) return 0;
        out[n++] = c;
    }
    if (n == 0u) return 0;
    if (!has_dot) {
        if (n + 4u >= cap || n + 4u >= S5_PLUGIN_NAME_MAX) return 0;
        out[n++] = '.'; out[n++] = 's'; out[n++] = '5'; out[n++] = 'p';
    }
    out[n] = '\0';
    return 1;
}

static const char *hr_plg_status_str(uint8_t st) {
    switch (st) {
        case S5_PLG_OK:        return "OK";
        case S5_PLG_ERR_OPEN:  return "ERR_OPEN";
        case S5_PLG_ERR_HDR:   return "ERR_HDR";
        case S5_PLG_ERR_CRC:   return "ERR_CRC";
        case S5_PLG_ERR_OOM:   return "ERR_OOM";
        case S5_PLG_ERR_RELOC: return "ERR_RELOC";
        case S5_PLG_ERR_INIT:  return "ERR_INIT";
        case S5_PLG_UNLOADED:  return "UNLOADED";
        case S5_PLG_QUIESCING: return "QUIESCING";
        default:               return "UNKNOWN";
    }
}

static void hr_free_buf(const S5CoreApi *api) {
    uint8_t *old = __atomic_exchange_n(&s_hr.buf, (uint8_t *)0, __ATOMIC_ACQ_REL);
    if (old) {
        s_hr.len      = 0u;
        s_hr.cap      = 0u;
        s_hr.overflow = 0u;
        if (api && api->heap_free)
            api->heap_free(old);
    }
}

static void hr_append_i32(char *buf, uint32_t *pos, uint32_t cap, int32_t v) {
    if (v < 0) {
        sb_ch(buf, pos, cap, '-');
        sb_u32(buf, pos, cap, (uint32_t)(-(v + 1)) + 1u);
    } else {
        sb_u32(buf, pos, cap, (uint32_t)v);
    }
}

/* ========================= LAYER 1: CPU3 LINUX SHELL ===================== */

static void ssh_hr_on_c3_out(void *ctx, uint32_t seq, int is_done, int32_t exit_code,
                             const uint8_t *data, uint32_t len) {
    if (!sshc_rt_try_ref()) return;
    sshc_srv_lock();
    SshServer *srv = (SshServer *)ctx;
    if (srv && s_hr.mode == SSH_HR_MODE_C3 && s_hr.c3_seq == seq && s_hr.c3_srv == srv) {
        if (!srv->sess.active) {
            __atomic_store_n(&s_hr.mode, SSH_HR_MODE_NONE, __ATOMIC_RELEASE);
            s_hr.c3_seq = 0u;
            s_hr.c3_srv = 0;
        } else {
            if (data && len > 0u) {
                (void)ssh_send_chan_data(srv, data, len, 0);
                srv->sess.idle_ticks = 0u;
            }
            if (is_done) {
                __atomic_store_n(&s_hr.mode, SSH_HR_MODE_NONE, __ATOMIC_RELEASE);
                s_hr.c3_seq = 0u;
                s_hr.c3_srv = 0;
                uint32_t rc = (exit_code >= 0) ? (uint32_t)exit_code : 1u;
                ssh_finish_channel(srv, rc);
            }
        }
    }
    sshc_srv_unlock();
    sshc_rt_unref();
}

__attribute__((noinline))
static void cmd_handle_c3_sh(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    if (!api || !api->net_c3_exec) {
        ssh_send_chan_str(srv, "ERR c3_sh requires newer S5_DK.BIN (S5NetSvc v2)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    const char *p = cmd_skip_ws(arg);
    uint32_t n = 0u;
    while (p && p[n] && p[n] != '\r' && p[n] != '\n') n++;
    while (n > 0u && (p[n - 1u] == ' ' || p[n - 1u] == '\t')) n--;
    if (n == 0u) {
        ssh_send_chan_str(srv, "ERR usage: c3_sh <cpu3 linux bash command>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (n >= sizeof(s_cmd_out)) {
        ssh_send_chan_str(srv, "ERR c3_sh command too long (max 1023 B)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    ssh_memcpy(s_cmd_out, p, n);
    s_cmd_out[n] = '\0';

    uint32_t seq = 0u;
    int rc = api->net_c3_exec(s_cmd_out, ssh_hr_on_c3_out, srv, &seq);
    if (rc != S5_NET_OK) {
        uint32_t op = 0u;
        sb_str(s_cmd_out, &op, sizeof(s_cmd_out), "ERR c3_exec failed rc=");
        hr_append_i32(s_cmd_out, &op, sizeof(s_cmd_out), (int32_t)rc);
        sb_ch(s_cmd_out, &op, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    s_hr.mode          = SSH_HR_MODE_C3;
    s_hr.c3_seq        = seq;
    s_hr.c3_srv        = srv;
    srv->sess.cmd_mode = SSH_CMD_EXT_STREAM;
}

/* ========================= LAYER 2: MODULES & HOTRUN ===================== */

__attribute__((noinline))
static void cmd_handle_mod_list(const S5CoreApi *api, SshServer *srv, int from_shell) {
    if (!api || !api->plugin_get_ledger) {
        ssh_send_chan_str(srv, "ERR mod_list requires newer S5_DK.BIN (S5SysSvc v3)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    const S5PluginLedger *lg = api->plugin_get_ledger();
    if (!lg) {
        ssh_send_chan_str(srv, "ERR ledger unavailable\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "plugins: listed=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), lg->listed_count);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " loaded=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), lg->loaded_count);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " failed=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), lg->failed_count);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " arena=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), lg->arena_used_bytes);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '/');
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), S5_PLUGIN_ARENA_TOTAL_SIZE);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "B\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);

    uint32_t cnt = lg->listed_count;
    if (cnt > S5_PLUGIN_MAX_COUNT) cnt = S5_PLUGIN_MAX_COUNT;
    for (uint32_t i = 0u; i < cnt; ++i) {
        const S5PluginRecord *r = &lg->records[i];
        p = 0u;
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "  [");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), i);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "] ");
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), r->name[0] ? r->name : "-");
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), ' ');
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), hr_plg_status_str(r->status));
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " base=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), r->load_base);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " pay=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), r->payload_size);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " bss=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), r->bss_size);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " crc=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), r->crc32);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " rc=");
        hr_append_i32(s_cmd_out, &p, sizeof(s_cmd_out), r->init_rc);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static int hr_is_self_netssh(const char *name) {
    static const char k_self[] = "netssh.s5p";
    if (!name) return 0;
    for (uint32_t i = 0u; ; ++i) {
        char a = name[i];
        char b = k_self[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
        if (a != b) return 0;
        if (b == '\0') return 1;
    }
}

static void cmd_handle_mod_unload(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    if (!api || !api->plugin_unload) {
        ssh_send_chan_str(srv, "ERR mod_unload requires newer S5_DK.BIN (S5SysSvc v3)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char raw[32], name[S5_PLUGIN_NAME_MAX];
    ssh_memset(name, 0u, (uint32_t)sizeof(name));
    const char *ap = arg;
    if (!cmd_next_tok(&ap, raw, sizeof(raw)) || !hr_normalize_mod_name(raw, name, sizeof(name))) {
        ssh_send_chan_str(srv, "ERR usage: mod_unload <plugin[.s5p]>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (hr_is_self_netssh(name)) {
        ssh_send_chan_str(srv, "ERR cannot unload/reload active netssh.s5p over itself (use USB DevLink or push SD + reboot)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (__atomic_load_n(&s_hr_poll_busy, __ATOMIC_ACQUIRE) != 0u) {
        ssh_send_chan_str(srv, "ERR deferred op busy\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    /* Defer plugin_unload out of s5_net_poll() so s5_net_release_owner() runs with poll_busy == 0 */
    hr_free_buf(api);
    ssh_memcpy(s_hr.name, name, S5_PLUGIN_NAME_MAX);
    s_hr.from_shell    = from_shell ? 1u : 0u;
    srv->sess.cmd_mode = SSH_CMD_EXT_STREAM;
    __atomic_store_n(&s_hr.mode, SSH_HR_MODE_PEND_UNLOAD, __ATOMIC_RELEASE);
}

__attribute__((noinline))
static void cmd_handle_mod_reload(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    if (!api || !api->plugin_hot_load || !api->heap_alloc || !api->heap_free) {
        ssh_send_chan_str(srv, "ERR mod_reload requires newer S5_DK.BIN (S5SysSvc v3)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char raw[32], name[S5_PLUGIN_NAME_MAX];
    ssh_memset(name, 0u, (uint32_t)sizeof(name));
    const char *ap = arg;
    if (!cmd_next_tok(&ap, raw, sizeof(raw)) || !hr_normalize_mod_name(raw, name, sizeof(name))) {
        ssh_send_chan_str(srv, "ERR usage: mod_reload <plugin[.s5p]>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (hr_is_self_netssh(name)) {
        ssh_send_chan_str(srv, "ERR cannot unload/reload active netssh.s5p over itself (use USB DevLink or push SD + reboot)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (__atomic_load_n(&s_hr_poll_busy, __ATOMIC_ACQUIRE) != 0u) {
        ssh_send_chan_str(srv, "ERR deferred op busy\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    /* Defer SD read + plugin_hot_load out of s5_net_poll() (poll_busy == 0) */
    hr_free_buf(api);
    ssh_memcpy(s_hr.name, name, S5_PLUGIN_NAME_MAX);
    s_hr.from_shell    = from_shell ? 1u : 0u;
    srv->sess.cmd_mode = SSH_CMD_EXT_STREAM;
    __atomic_store_n(&s_hr.mode, SSH_HR_MODE_PEND_RELOAD, __ATOMIC_RELEASE);
}

__attribute__((noinline))
static void cmd_handle_mod_push(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    if (!api || !api->plugin_hot_load || !api->heap_alloc || !api->heap_free) {
        ssh_send_chan_str(srv, "ERR mod_push requires newer S5_DK.BIN (S5SysSvc v3)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char raw[32], name[S5_PLUGIN_NAME_MAX];
    ssh_memset(name, 0u, (uint32_t)sizeof(name));
    const char *ap = arg;
    if (!cmd_next_tok(&ap, raw, sizeof(raw)) || !hr_normalize_mod_name(raw, name, sizeof(name))) {
        ssh_send_chan_str(srv, "ERR usage: mod_push <plugin[.s5p]> (stream .s5p on stdin)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (hr_is_self_netssh(name)) {
        ssh_send_chan_str(srv, "ERR cannot unload/reload active netssh.s5p over itself (use USB DevLink or push SD + reboot)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (__atomic_load_n(&s_hr_poll_busy, __ATOMIC_ACQUIRE) != 0u) {
        ssh_send_chan_str(srv, "ERR deferred op busy\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    hr_free_buf(api);
    uint8_t *buf = (uint8_t *)api->heap_alloc(SSH_MOD_PUSH_MAX, 64u);
    if (!buf) {
        ssh_send_chan_str(srv, "ERR heap_alloc failed for mod_push\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    s_hr.buf           = buf;
    s_hr.len           = 0u;
    s_hr.cap           = SSH_MOD_PUSH_MAX;
    s_hr.overflow      = 0u;
    ssh_memcpy(s_hr.name, name, S5_PLUGIN_NAME_MAX);
    srv->sess.cmd_mode = SSH_CMD_EXT_STREAM;
    __atomic_store_n(&s_hr.mode, SSH_HR_MODE_MOD_PUSH, __ATOMIC_RELEASE);
}

__attribute__((noinline))
static void cmd_handle_hotrun(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    if (!api || !api->plugin_hot_run || !api->heap_alloc || !api->heap_free) {
        ssh_send_chan_str(srv, "ERR hotrun requires newer S5_DK.BIN (S5SysSvc v3)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (__atomic_load_n(&s_hr_poll_busy, __ATOMIC_ACQUIRE) != 0u) {
        ssh_send_chan_str(srv, "ERR deferred op busy\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    hr_free_buf(api);
    uint8_t *buf = (uint8_t *)api->heap_alloc(SSH_HOTRUN_BIN_MAX, 64u);
    if (!buf) {
        ssh_send_chan_str(srv, "ERR heap_alloc failed for hotrun\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    const char *p = cmd_skip_ws(arg);
    uint32_t n = 0u;
    while (p && p[n] && p[n] != '\r' && p[n] != '\n' && n + 1u < sizeof(s_hr.arg)) {
        s_hr.arg[n] = p[n];
        n++;
    }
    while (n > 0u && (s_hr.arg[n - 1u] == ' ' || s_hr.arg[n - 1u] == '\t')) n--;
    s_hr.arg[n] = '\0';

    s_hr.buf           = buf;
    s_hr.len           = 0u;
    s_hr.cap           = SSH_HOTRUN_BIN_MAX;
    s_hr.overflow      = 0u;
    srv->sess.cmd_mode = SSH_CMD_EXT_STREAM;
    __atomic_store_n(&s_hr.mode, SSH_HR_MODE_HOTRUN, __ATOMIC_RELEASE);
}

/* ========================= STREAMING CALLBACKS =========================== */

static void s5_ssh_hr_on_data(const S5CoreApi *api, SshServer *srv, const uint8_t *data, uint32_t len) {
    (void)api; (void)srv;
    if (s_hr.mode != SSH_HR_MODE_MOD_PUSH && s_hr.mode != SSH_HR_MODE_HOTRUN)
        return;
    if (!s_hr.buf || s_hr.overflow)
        return;
    if (len > s_hr.cap - s_hr.len) {
        s_hr.overflow = 1u;
        return;
    }
    if (len > 0u) {
        ssh_memcpy(s_hr.buf + s_hr.len, data, len);
        s_hr.len += len;
    }
}

__attribute__((noinline))
static void s5_ssh_hr_on_eof(const S5CoreApi *api, SshServer *srv) {
    uint8_t mode = s_hr.mode;
    if (mode != SSH_HR_MODE_MOD_PUSH && mode != SSH_HR_MODE_HOTRUN)
        return;

    if (!s_hr.buf || s_hr.overflow || s_hr.len < (uint32_t)sizeof(S5PluginHeader)) {
        uint8_t ovf = s_hr.overflow;
        s_hr.mode = SSH_HR_MODE_NONE;
        hr_free_buf(api);
        ssh_send_chan_str(srv, ovf ? "ERR payload exceeds RAM limit\n" : "ERR empty or truncated S5P3 payload\n", 1);
        ssh_finish_channel(srv, 1u);
        return;
    }

    /* Defer execution to s5_ssh_hr_poll_deferred() OUTSIDE s5_net_poll() (poll_busy == 0) */
    __atomic_store_n(&s_hr.mode,
                     (mode == SSH_HR_MODE_MOD_PUSH) ? SSH_HR_MODE_PEND_PUSH : SSH_HR_MODE_PEND_HOTRUN,
                     __ATOMIC_RELEASE);
}

__attribute__((noinline))
static void s5_ssh_hr_poll_deferred(const S5CoreApi *api, SshServer *srv) {
    if (__atomic_load_n(&s_hr.mode, __ATOMIC_ACQUIRE) < SSH_HR_MODE_PEND_UNLOAD)
        return;
    if (!api || !srv)
        return;

    /* Step 1: Under s_srv_lock, atomically claim mode, staging buffer, and session+cmd snapshot. */
    sshc_srv_lock();
    uint8_t mode = __atomic_load_n(&s_hr.mode, __ATOMIC_ACQUIRE);
    if (mode < SSH_HR_MODE_PEND_UNLOAD) {
        sshc_srv_unlock();
        return;
    }
    __atomic_store_n(&s_hr.mode, SSH_HR_MODE_NONE, __ATOMIC_RELEASE);
    uint32_t len = s_hr.len;
    uint8_t *buf = __atomic_exchange_n(&s_hr.buf, (uint8_t *)0, __ATOMIC_ACQ_REL);
    if (buf) {
        s_hr.len      = 0u;
        s_hr.cap      = 0u;
        s_hr.overflow = 0u;
    }
    int      active     = srv->sess.active ? 1 : 0;
    int32_t  orig_cid   = srv->sess.conn_id;
    uint32_t orig_sess  = srv->total_sessions;
    uint32_t orig_cmd   = srv->cmd_count;
    int      from_shell = s_hr.from_shell ? 1 : 0;
    if (active)
        srv->sess.cmd_mode = SSH_CMD_NONE;
    sshc_srv_unlock();

    if (!active) {
        if (buf && api->heap_free) api->heap_free(buf);
        return;
    }

    char msg[160];

    if (mode == SSH_HR_MODE_PEND_UNLOAD) {
        int rc = api->plugin_unload(s_hr.name);
        uint32_t p = 0u;
        if (rc == 0) {
            sb_str(msg, &p, sizeof(msg), "OK unloaded ");
            sb_str(msg, &p, sizeof(msg), s_hr.name);
            sb_ch(msg, &p, sizeof(msg), '\n');
        } else {
            sb_str(msg, &p, sizeof(msg), "ERR unload ");
            sb_str(msg, &p, sizeof(msg), s_hr.name);
            sb_str(msg, &p, sizeof(msg), " rc=");
            hr_append_i32(msg, &p, sizeof(msg), (int32_t)rc);
            sb_ch(msg, &p, sizeof(msg), '\n');
        }
        sshc_srv_lock();
        if (hr_same_session_cmd(srv, orig_cid, orig_sess, orig_cmd)) {
            ssh_send_chan_str(srv, msg, (rc == 0) ? 0 : 1);
            cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
        }
        sshc_srv_unlock();
        return;
    }

    if (mode == SSH_HR_MODE_PEND_RELOAD) {
        uint8_t *rbuf = (uint8_t *)api->heap_alloc(SSH_MOD_PUSH_MAX, 64u);
        if (!rbuf) {
            sshc_srv_lock();
            if (hr_same_session_cmd(srv, orig_cid, orig_sess, orig_cmd)) {
                ssh_send_chan_str(srv, "ERR heap_alloc failed for mod_reload\n", 1);
                cmd_finish(srv, from_shell, 1u);
            }
            sshc_srv_unlock();
            return;
        }
        char path[64];
        uint32_t got = 0u;
        int read_ok = 0;
        for (uint32_t d = 0u; d < 2u && !read_ok; ++d) {
            uint32_t pp = 0u;
            sb_str(path, &pp, sizeof(path), d == 0u ? "A:\\MODS\\" : "B:\\MODS\\");
            sb_str(path, &pp, sizeof(path), s_hr.name);
            if (api->file_validate_83 && api->file_validate_83(path) != 0)
                continue;
            if (api->file_read_all(path, rbuf, SSH_MOD_PUSH_MAX, &got) == 0 &&
                got >= (uint32_t)sizeof(S5PluginHeader))
                read_ok = 1;
        }
        if (!read_ok) {
            api->heap_free(rbuf);
            sshc_srv_lock();
            if (hr_same_session_cmd(srv, orig_cid, orig_sess, orig_cmd)) {
                ssh_send_chan_str(srv, "ERR failed to read A:\\MODS\\ or B:\\MODS\\ file\n", 1);
                cmd_finish(srv, from_shell, 1u);
            }
            sshc_srv_unlock();
            return;
        }
        uint32_t slot = 0u, base = 0u;
        int32_t init_rc = 0;
        int rc = api->plugin_hot_load(s_hr.name, rbuf, got, &slot, &base, &init_rc);
        api->heap_free(rbuf);

        uint32_t p = 0u;
        if (rc == (int)S5_PLG_OK) {
            sb_str(msg, &p, sizeof(msg), "OK reloaded ");
            sb_str(msg, &p, sizeof(msg), s_hr.name);
            sb_str(msg, &p, sizeof(msg), " slot=");
            sb_u32(msg, &p, sizeof(msg), slot);
            sb_str(msg, &p, sizeof(msg), " base=0x");
            sb_hex8(msg, &p, sizeof(msg), base);
            sb_str(msg, &p, sizeof(msg), " init_rc=");
            hr_append_i32(msg, &p, sizeof(msg), init_rc);
            sb_ch(msg, &p, sizeof(msg), '\n');
        } else {
            sb_str(msg, &p, sizeof(msg), "ERR mod_reload ");
            sb_str(msg, &p, sizeof(msg), s_hr.name);
            sb_str(msg, &p, sizeof(msg), " rc=");
            hr_append_i32(msg, &p, sizeof(msg), (int32_t)rc);
            sb_str(msg, &p, sizeof(msg), " init_rc=");
            hr_append_i32(msg, &p, sizeof(msg), init_rc);
            sb_ch(msg, &p, sizeof(msg), '\n');
        }
        sshc_srv_lock();
        if (hr_same_session_cmd(srv, orig_cid, orig_sess, orig_cmd)) {
            ssh_send_chan_str(srv, msg, (rc == (int)S5_PLG_OK) ? 0 : 1);
            cmd_finish(srv, from_shell, (rc == (int)S5_PLG_OK) ? 0u : 1u);
        }
        sshc_srv_unlock();
        return;
    }

    if (mode == SSH_HR_MODE_PEND_PUSH) {
        uint32_t slot = 0u, base = 0u;
        int32_t init_rc = 0;
        int rc = buf ? api->plugin_hot_load(s_hr.name, buf, len, &slot, &base, &init_rc) : (int)S5_PLG_ERR_HDR;
        if (buf && api->heap_free) api->heap_free(buf);

        uint32_t p = 0u;
        if (rc == (int)S5_PLG_OK) {
            sb_str(msg, &p, sizeof(msg), "OK hot_loaded ");
            sb_str(msg, &p, sizeof(msg), s_hr.name);
            sb_str(msg, &p, sizeof(msg), " slot=");
            sb_u32(msg, &p, sizeof(msg), slot);
            sb_str(msg, &p, sizeof(msg), " base=0x");
            sb_hex8(msg, &p, sizeof(msg), base);
            sb_str(msg, &p, sizeof(msg), " init_rc=");
            hr_append_i32(msg, &p, sizeof(msg), init_rc);
            sb_ch(msg, &p, sizeof(msg), '\n');
        } else {
            sb_str(msg, &p, sizeof(msg), "ERR mod_push ");
            sb_str(msg, &p, sizeof(msg), s_hr.name);
            sb_str(msg, &p, sizeof(msg), " rc=");
            hr_append_i32(msg, &p, sizeof(msg), (int32_t)rc);
            sb_str(msg, &p, sizeof(msg), " init_rc=");
            hr_append_i32(msg, &p, sizeof(msg), init_rc);
            sb_ch(msg, &p, sizeof(msg), '\n');
        }
        sshc_srv_lock();
        if (hr_same_session_cmd(srv, orig_cid, orig_sess, orig_cmd)) {
            ssh_send_chan_str(srv, msg, (rc == (int)S5_PLG_OK) ? 0 : 1);
            ssh_finish_channel(srv, (rc == (int)S5_PLG_OK) ? 0u : 1u);
        }
        sshc_srv_unlock();
        return;
    }

    /* SSH_HR_MODE_PEND_HOTRUN */
    char *out = (char *)api->heap_alloc(SSH_HOTRUN_OUT_CAP, 16u);
    if (!out) {
        if (buf && api->heap_free) api->heap_free(buf);
        sshc_srv_lock();
        if (hr_same_session_cmd(srv, orig_cid, orig_sess, orig_cmd)) {
            ssh_send_chan_str(srv, "ERR heap_alloc failed for hotrun output\n", 1);
            ssh_finish_channel(srv, 1u);
        }
        sshc_srv_unlock();
        return;
    }
    int32_t user_rc = 0;
    int rc = buf ? api->plugin_hot_run(buf, len, s_hr.arg, out, SSH_HOTRUN_OUT_CAP, &user_rc) : (int)S5_PLG_ERR_HDR;
    if (buf && api->heap_free) api->heap_free(buf);

    if (rc != (int)S5_PLG_OK) {
        api->heap_free(out);
        uint32_t p = 0u;
        sb_str(msg, &p, sizeof(msg), "ERR hotrun failed rc=");
        hr_append_i32(msg, &p, sizeof(msg), (int32_t)rc);
        sb_str(msg, &p, sizeof(msg), " (2=HDR 3=CRC 4=OOM 5=RELOC)\n");
        sshc_srv_lock();
        if (hr_same_session_cmd(srv, orig_cid, orig_sess, orig_cmd)) {
            ssh_send_chan_str(srv, msg, 1);
            ssh_finish_channel(srv, 1u);
        }
        sshc_srv_unlock();
        return;
    }
    uint32_t out_len = 0u;
    while (out_len < SSH_HOTRUN_OUT_CAP && out[out_len] != '\0')
        out_len++;
    sshc_srv_lock();
    if (hr_same_session_cmd(srv, orig_cid, orig_sess, orig_cmd)) {
        if (out_len > 0u)
            (void)ssh_send_chan_data(srv, out, out_len, 0);
        ssh_finish_channel(srv, (uint32_t)user_rc);
    }
    sshc_srv_unlock();
    api->heap_free(out);
}

static void s5_ssh_hr_on_abort(const S5CoreApi *api, SshServer *srv) {
    (void)srv;
    if (s_hr.mode == SSH_HR_MODE_C3) {
        if (s_hr.c3_seq != 0u && api && api->net_c3_exec_abort)
            api->net_c3_exec_abort(s_hr.c3_seq);
        s_hr.c3_seq = 0u;
        s_hr.c3_srv = 0;
    }
    hr_free_buf(api);
    __atomic_store_n(&s_hr.mode, SSH_HR_MODE_NONE, __ATOMIC_RELEASE);
}

static void s5_ssh_hr_poweroff_reset(void) {
    __atomic_store_n(&s_hr_poll_busy, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_hr.mode, SSH_HR_MODE_NONE, __ATOMIC_RELEASE);
    s_hr.c3_seq = 0u;
    s_hr.c3_srv = 0;
    s_hr.buf    = 0;
    s_hr.len    = 0u;
    s_hr.cap    = 0u;
}

static int s5_ssh_exec_hotrun(const S5CoreApi *api, SshServer *srv,
                              const char *verb, const char *arg, int from_shell) {
    if (cmd_streq(verb, "c3_sh") || cmd_streq(verb, "c3")) {
        cmd_handle_c3_sh(api, srv, arg, from_shell);
        return 1;
    }
    if (cmd_streq(verb, "mod_list"))   { cmd_handle_mod_list(api, srv, from_shell); return 1; }
    if (cmd_streq(verb, "mod_unload")) { cmd_handle_mod_unload(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "mod_reload")) { cmd_handle_mod_reload(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "mod_push"))   { cmd_handle_mod_push(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "hotrun"))     { cmd_handle_hotrun(api, srv, arg, from_shell); return 1; }
    return 0;
}

#endif /* S5_SSH_HOTRUN_H */
