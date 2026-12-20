/* Wi-Fi Remote Debug Server Plugin: netssh.s5p (strict FAT32 8.3)
 *
 * Built strictly on top of DevKit's general-purpose s5_net cross-CPU TCP layer:
 *   - Strict Zero-Overhead when disabled (default OFF): no ICC kicks, no SHM touches,
 *     Linux s5netd stays in 0% CPU kernel read(/dev/icc2) sleep.
 *   - Ultra-lean S5 Wire v2.0 plaintext framed binary protocol (companion: tools/s5_ssh_dev.py):
 *       Transport : CLEARTEXT TCP (NO encryption! Intended ONLY for standalone camera AP
 *                   or trusted local dev LAN — never expose to untrusted networks)
 *       Auth      : constant-time token (default "lumixs5", optional A:\SSH.CFG override)
 *                   with global cross-session backoff lockout on repeated failures
 *   - Commands  : status, reboot, get_file, send_file, rm, stat, crc32, mem_read/dump/find/snap/diff,
 *                 patch/poke (49-redline guarded), trace_*, watch_*, call, udp_echo, bt_*, log
 *   - Control Center UI: L1 tab "网络调试" (GB2312 L1 + ASCII -> 0B font bloat)
 */
#include "s5_plugin_abi.h"
#include "netssh_inc/s5_ssh_proto.h"
#include "netssh_inc/s5_ssh_cmds.h"

#define FOURCC_NETSSH     0x4853534Eu /* "NSSH" */
#define SSH_DEFAULT_PORT  2222
#define SSH_DEFAULT_PASS  "lumixs5"

static const S5TrEntry k_ssh_tr[] = {
    TRANSLATION("ssh.dlg.cancel",           S5_LANG_EN, "Cancel"),
    TRANSLATION("ssh.dlg.cancel",           S5_LANG_ZH, "取消"),
    TRANSLATION("ssh.dlg.no_net.msg",       S5_LANG_EN, "CPU3 net bridge (s5netd) not found.\nNet Debug requires NET base FW:\nS5___V29_DEVKIT_NET.bin"),
    TRANSLATION("ssh.dlg.no_net.msg",       S5_LANG_ZH, "未检测到 CPU3 网络桥接 (s5netd)\n网络调试插件需刷入 NET 底座固件:\nS5___V29_DEVKIT_NET.bin"),
    TRANSLATION("ssh.dlg.no_net.title",     S5_LANG_EN, "NET Base FW Required"),
    TRANSLATION("ssh.dlg.no_net.title",     S5_LANG_ZH, "需要 NET 底座固件"),
    TRANSLATION("ssh.dlg.ok",               S5_LANG_EN, "OK"),
    TRANSLATION("ssh.dlg.ok",               S5_LANG_ZH, "知道了"),
    TRANSLATION("ssh.dlg.reboot.msg",       S5_LANG_EN, "Save config and cold-reboot camera?\nEnsure SD card is not in use."),
    TRANSLATION("ssh.dlg.reboot.msg",       S5_LANG_ZH, "将保存配置并执行相机硬件冷重启\n请确保未在读写SD卡"),
    TRANSLATION("ssh.dlg.reboot.ok",        S5_LANG_EN, "Reboot"),
    TRANSLATION("ssh.dlg.reboot.ok",        S5_LANG_ZH, "重启"),
    TRANSLATION("ssh.dlg.reboot.title",     S5_LANG_EN, "Confirm Cold Reboot"),
    TRANSLATION("ssh.dlg.reboot.title",     S5_LANG_ZH, "确认冷重启"),
    TRANSLATION("ssh.item.addr",            S5_LANG_EN, "Address"),
    TRANSLATION("ssh.item.addr",            S5_LANG_ZH, "连接地址"),
    TRANSLATION("ssh.item.net_en",          S5_LANG_EN, "Network Bridge"),
    TRANSLATION("ssh.item.net_en",          S5_LANG_ZH, "网络层总开关"),
    TRANSLATION("ssh.item.port",            S5_LANG_EN, "Listen Port"),
    TRANSLATION("ssh.item.port",            S5_LANG_ZH, "监听端口"),
    TRANSLATION("ssh.item.reboot",          S5_LANG_EN, "Cold Reboot"),
    TRANSLATION("ssh.item.reboot",          S5_LANG_ZH, "相机冷重启"),
    TRANSLATION("ssh.item.ssh_en",          S5_LANG_EN, "Debug Server (Plain)"),
    TRANSLATION("ssh.item.ssh_en",          S5_LANG_ZH, "调试服务(明文)"),
    TRANSLATION("ssh.item.stats",           S5_LANG_EN, "Auth & Stats"),
    TRANSLATION("ssh.item.stats",           S5_LANG_ZH, "认证与统计"),
    TRANSLATION("ssh.st.held",              S5_LANG_EN, "Bridge held by other plugin"),
    TRANSLATION("ssh.st.held",              S5_LANG_ZH, "桥接由其他插件保持"),
    TRANSLATION("ssh.st.no_net",            S5_LANG_EN, "NET base FW required"),
    TRANSLATION("ssh.st.no_net",            S5_LANG_ZH, "需刷入 NET 底座固件"),
    TRANSLATION("ssh.st.off",               S5_LANG_EN, "OFF (0 overhead)"),
    TRANSLATION("ssh.st.off",               S5_LANG_ZH, "已关闭 (零开销)"),
    TRANSLATION("ssh.st.ssh_idle",          S5_LANG_EN, " (SSH idle)"),
    TRANSLATION("ssh.st.ssh_idle",          S5_LANG_ZH, " (SSH未监听)"),
    TRANSLATION("ssh.st.wait_cpu3",         S5_LANG_EN, "Waiting for CPU3 bridge..."),
    TRANSLATION("ssh.st.wait_cpu3",         S5_LANG_ZH, "等待CPU3桥接..."),
    TRANSLATION("ssh.st.wait_wifi",         S5_LANG_EN, "Ready / Enable camera Wi-Fi"),
    TRANSLATION("ssh.st.wait_wifi",         S5_LANG_ZH, "就绪 / 请开原厂Wi-Fi"),
    TRANSLATION("ssh.stat.cmd",             S5_LANG_EN, " Cmd:"),
    TRANSLATION("ssh.stat.cmd",             S5_LANG_ZH, " 命令:"),
    TRANSLATION("ssh.stat.pass_custom",     S5_LANG_EN, "Custom pass"),
    TRANSLATION("ssh.stat.pass_custom",     S5_LANG_ZH, "自定义口令"),
    TRANSLATION("ssh.stat.pass_def",        S5_LANG_EN, "Default pass"),
    TRANSLATION("ssh.stat.pass_def",        S5_LANG_ZH, "默认口令"),
    TRANSLATION("ssh.stat.sess",            S5_LANG_EN, " Sess:"),
    TRANSLATION("ssh.stat.sess",            S5_LANG_ZH, " 会话:"),
    TRANSLATION("ssh.tab",                  S5_LANG_EN, "Net Debug"),
    TRANSLATION("ssh.tab",                  S5_LANG_ZH, "网络调试"),
    TRANSLATION("ssh.toast.busy",           S5_LANG_EN, "Net bridge busy, retry later"),
    TRANSLATION("ssh.toast.busy",           S5_LANG_ZH, "网络桥接忙，请稍后重试"),
    TRANSLATION("ssh.toast.listen_fail",    S5_LANG_EN, "SSH listen failed"),
    TRANSLATION("ssh.toast.listen_fail",    S5_LANG_ZH, "SSH 端口监听失败"),
    TRANSLATION("ssh.toast.net_fail",       S5_LANG_EN, "Failed to enable network"),
    TRANSLATION("ssh.toast.net_fail",       S5_LANG_ZH, "网络层开启失败"),
    TRANSLATION("ssh.toast.net_off",        S5_LANG_EN, "Network OFF (0 overhead)"),
    TRANSLATION("ssh.toast.net_off",        S5_LANG_ZH, "网络层已关闭 (0开销)"),
    TRANSLATION("ssh.toast.net_on",         S5_LANG_EN, "Network enabled"),
    TRANSLATION("ssh.toast.net_on",         S5_LANG_ZH, "网络层已开启"),
    TRANSLATION("ssh.toast.no_net",         S5_LANG_EN, "NET base firmware required"),
    TRANSLATION("ssh.toast.no_net",         S5_LANG_ZH, "需要刷入 NET 底座固件"),
    TRANSLATION("ssh.toast.off_held",       S5_LANG_EN, "OFF (kept up by other plugin)"),
    TRANSLATION("ssh.toast.off_held",       S5_LANG_ZH, "已关闭(其他插件保持桥接)"),
    TRANSLATION("ssh.toast.ssh_fail_net_on",S5_LANG_EN, "Net ON, SSH listen failed"),
    TRANSLATION("ssh.toast.ssh_fail_net_on",S5_LANG_ZH, "网络层已开，SSH监听失败"),
};

void *memset(void *dst, int c, unsigned int n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, unsigned int n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static const S5CoreApi *s_api = 0;
static S5KvHandle       s_kv  = S5_KV_INVALID_HANDLE;

static int32_t       s_net_enable   = 0; /* Default OFF -> strict 0 overhead! */
static int32_t       s_ssh_enable   = 1; /* Auto-listen when net layer / Wi-Fi is active */
static int32_t       s_ssh_port     = SSH_DEFAULT_PORT;
static int32_t       s_listener_id  = -1;
static uint8_t       s_net_held     = 0u; /* Tracks this plugin's refcount hold on s5_net */
static uint8_t       s_srv_inited   = 0u;
static uint8_t       s_custom_pass  = 0u;
static uint8_t       s_retry_left   = 0u; /* Bounded cold-boot retry budget when s_net_enable=1 */
static S5SchedHandle s_sync_timer   = S5_SCHED_INVALID_HANDLE;
static char          s_cfg_pass[32];
static SshServer    *s_ssh_srv      = 0; /* Lazily allocated via Core s5_heap only when listening (0 B when OFF!) */

/* ============================================================================
 * Helpers (Zero-libc, stack-bounded)
 * ============================================================================ */

static void netssh_append_str(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (s && *s && *pos + 1u < cap) buf[(*pos)++] = *s++;
    if (cap > 0u) buf[*pos] = '\0';
}

static void netssh_append_u32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = ssh_fmt_u32(tmp, v);
    for (uint32_t i = 0u; i < n && *pos + 1u < cap; ++i) buf[(*pos)++] = tmp[i];
    if (cap > 0u) buf[*pos] = '\0';
}

static void netssh_append_ipv4(char *buf, uint32_t *pos, uint32_t cap, uint32_t ip_be) {
    uint8_t b0 = (uint8_t)(ip_be & 0xFFu);
    uint8_t b1 = (uint8_t)((ip_be >> 8) & 0xFFu);
    uint8_t b2 = (uint8_t)((ip_be >> 16) & 0xFFu);
    uint8_t b3 = (uint8_t)((ip_be >> 24) & 0xFFu);
    netssh_append_u32(buf, pos, cap, b0); netssh_append_str(buf, pos, cap, ".");
    netssh_append_u32(buf, pos, cap, b1); netssh_append_str(buf, pos, cap, ".");
    netssh_append_u32(buf, pos, cap, b2); netssh_append_str(buf, pos, cap, ".");
    netssh_append_u32(buf, pos, cap, b3);
}

static void netssh_load_cfg_pass(void) {
    /* Default password, optionally overridden by A:\SSH.CFG or B:\SSH.CFG (line starting with "pass=") */
    const char *def = SSH_DEFAULT_PASS;
    uint32_t n = 0u;
    while (def[n] && n + 1u < sizeof(s_cfg_pass)) { s_cfg_pass[n] = def[n]; n++; }
    s_cfg_pass[n] = '\0';
    s_custom_pass = 0u;

    static const char *const PATHS[2] = { "A:\\SSH.CFG", "B:\\SSH.CFG" };
    char buf[512];
    for (uint32_t d = 0u; d < 2u; ++d) {
        uint32_t got = 0u;
        if (s_api->file_read_all(PATHS[d], buf, sizeof(buf) - 1u, &got) == 0 && got > 5u) {
            buf[got] = '\0';
            uint32_t i = 0u;
            while (i < got) {
                while (i < got && (buf[i] == ' ' || buf[i] == '\t')) i++;
                if (i < got && buf[i] != '#' && buf[i] != ';' &&
                    i + 5u < got &&
                    buf[i]=='p' && buf[i+1]=='a' && buf[i+2]=='s' && buf[i+3]=='s' && buf[i+4]=='=') {
                    uint32_t j = 0u;
                    const char *p = buf + i + 5u;
                    while (p[j] && p[j] != '\r' && p[j] != '\n' && p[j] != ' ' && p[j] != '\t' &&
                           j + 1u < sizeof(s_cfg_pass)) {
                        s_cfg_pass[j] = p[j];
                        j++;
                    }
                    if (j > 0u) {
                        s_cfg_pass[j] = '\0';
                        s_custom_pass = 1u;
                        return;
                    }
                }
                while (i < got && buf[i] != '\n') i++;
                if (i < got && buf[i] == '\n') i++;
            }
        }
    }
}

/* ============================================================================
 * SshBackend -> S5CoreApi Wiring
 * ============================================================================ */

static int be_tcp_send(void *ctx, int32_t cid, const void *data, uint32_t len) {
    (void)ctx;
    return s_api->net_tcp_send(cid, data, len);
}

static void be_tcp_close(void *ctx, int32_t cid) {
    (void)ctx;
    (void)s_api->net_tcp_close(cid);
}

static int be_file_open(void *ctx, const char *path, uint32_t wr, uint32_t *out_fd) {
    (void)ctx;
    if (s_api->file_validate_83(path) != 0) return -1;
    return s_api->file_open(path, wr ? S5_FOPEN_WRITE : S5_FOPEN_READ, out_fd);
}

static int be_file_read(void *ctx, uint32_t fd, void *dst, uint32_t len, uint32_t *out_r) {
    (void)ctx;
    uint32_t got = s_api->file_read(fd, dst, len);
    if (out_r) *out_r = got;
    return 0;
}

static int be_file_write(void *ctx, uint32_t fd, const void *src, uint32_t len, uint32_t *out_w) {
    (void)ctx;
    int rc = s_api->file_write(fd, src, len);
    if (out_w) *out_w = (rc == 0) ? len : 0u;
    return rc;
}

static int be_file_close(void *ctx, uint32_t fd) {
    (void)ctx;
    s_api->file_close(fd);
    return 0;
}

static void be_on_reboot(void *ctx) {
    (void)ctx;
    S5_API_LOG(s_api, "[netssh] executing safe cold reboot\n");
    s_api->yield_ms(200u);
    s_api->hw_cold_reboot();
}

static void be_log_str(void *ctx, const char *msg) {
    (void)ctx;
    S5_API_LOG(s_api, msg);
}

static int be_exec_ext(void *ctx, SshServer *srv, const char *verb, const char *arg, int from_shell) {
    (void)ctx;
    return s5_ssh_exec_ext(s_api, srv, verb, arg, from_shell);
}

/* ============================================================================
 * s5_net Callbacks -> SshServer
 * ============================================================================ */

static void netssh_on_accept(void *ctx, int32_t lid, int32_t cid, uint32_t ip, uint16_t port) {
    (void)ctx; (void)lid; (void)ip; (void)port;
    if (!s_ssh_srv) return;
    ssh_server_on_accept(s_ssh_srv, cid);
    s_api->ui_invalidate();
}

static void netssh_on_event(void *ctx, int32_t cid, uint32_t ev, const uint8_t *data, uint32_t len) {
    (void)ctx;
    if (ev == S5_NET_EV_DATA) {
        if (s_ssh_srv) ssh_server_on_data(s_ssh_srv, cid, data, len);
    } else if (ev == S5_NET_EV_CLOSED) {
        int was_sess = (s_ssh_srv && s_ssh_srv->sess.active && s_ssh_srv->sess.conn_id == cid) ? 1 : 0;
        if (s_ssh_srv) ssh_server_on_close(s_ssh_srv, cid);
        if (!was_sess && cid == s_listener_id) {
            /* Listener failed (e.g. LISTEN_ACK error) or torn down -> allow sync timer to re-bind */
            s_listener_id = -1;
        }
        if (s_api && s_api->net_is_enabled && !s_api->net_is_enabled()) {
            /* Core s5_net stopped (e.g. Wi-Fi turned off or auto-fuse tripped): cleanly revert local state */
            s5_ssh_bt_deinit(s_api);
            if (s_net_held) s_net_enable = 0;
            s_net_held    = 0u;
            s_listener_id = -1;
        }
        s_api->ui_invalidate();
    } else if (ev == S5_NET_EV_TICK) {
        s5_ssh_watch_tick();
        if (s_ssh_srv) ssh_server_tick(s_ssh_srv);
    }
}

/* ============================================================================
 * Apply Enable / Disable & Listener Lifecycle
 * ============================================================================ */

static void netssh_stop_listener(void) {
    if (s_ssh_srv && s_ssh_srv->sess.active) {
        ssh_abort_session(s_ssh_srv);
    }
    if (s_listener_id >= 0) {
        (void)s_api->net_tcp_unlisten(s_listener_id);
        s_listener_id = -1;
    }
}

static void netssh_free_srv(void) {
    if (s_ssh_srv && s_api && s_api->heap_free) {
        s_api->heap_free(s_ssh_srv);
        s_ssh_srv = 0;
    }
    s_srv_inited = 0u;
}

static int netssh_ensure_srv(void) {
    if (!s_ssh_srv) {
        if (!s_api || !s_api->heap_alloc)
            return -1;
        s_ssh_srv = (SshServer *)s_api->heap_alloc((uint32_t)sizeof(SshServer), 64u);
        if (!s_ssh_srv)
            return -1;
        memset(s_ssh_srv, 0, sizeof(SshServer));
    }
    if (!s_srv_inited) {
        netssh_load_cfg_pass();
        SshBackend be = {
            0, be_tcp_send, be_tcp_close,
            be_file_open, be_file_read, be_file_write, be_file_close,
            be_on_reboot, be_log_str, be_exec_ext
        };
        ssh_server_init(s_ssh_srv, &be, s_cfg_pass);
        s_srv_inited = 1u;
    }
    return 0;
}

static int netssh_apply_state(void) {
    if (!s_net_enable) {
        s_retry_left = 0u;
        s5_ssh_bt_deinit(s_api);
        if (s_net_held) {
            /* Stop our listener before dropping our own s5_net hold so refcnt=0 tears down cleanly */
            s5_ssh_debug_cleanup(s_api);
            netssh_stop_listener();
            netssh_free_srv();
            s_net_held = 0u;
            (void)s_api->net_set_enabled(0);
        }
        /* Passive Wi-Fi auto-attach: if Core Wi-Fi (or another plugin) already has s5_net UP
         * and the user has Debug Server (s_ssh_enable) ON, bind port 2222 automatically without
         * taking an extra s5_net refcount (0 overhead when Wi-Fi is OFF!). */
        if (s_ssh_enable && s_api && s_api->net_is_enabled && s_api->net_is_enabled()) {
            S5NetStatus st;
            if (s_api->net_get_status(&st) == S5_NET_OK && st.linux_ready && st.wifi_up && st.ipv4_be != 0u) {
                if (s_listener_id < 0 && netssh_ensure_srv() == 0) {
                    s_listener_id = s_api->net_tcp_listen((uint16_t)s_ssh_port,
                                                          netssh_on_accept, netssh_on_event, 0);
                }
            }
        } else {
            s5_ssh_debug_cleanup(s_api);
            netssh_stop_listener();
            netssh_free_srv();
        }
        return S5_NET_OK;
    }
    if (netssh_ensure_srv() != 0)
        return -1;
    if (!s_net_held) {
        int nrc = s_api->net_set_enabled(1);
        if (nrc != S5_NET_OK) {
            netssh_free_srv();
            return nrc;
        }
        s_net_held = 1u;
        s_retry_left = 0u;
    }
    if (s_net_held) {
        s5_ssh_bt_init(s_api);
    }
    if (s_net_held && s_ssh_enable) {
        if (s_listener_id < 0) {
            s_listener_id = s_api->net_tcp_listen((uint16_t)s_ssh_port,
                                                  netssh_on_accept, netssh_on_event, 0);
        }
    } else {
        netssh_stop_listener();
    }
    return S5_NET_OK;
}

static void netssh_sync_timer_cb(void *ctx, uint32_t elapsed_ms) {
    (void)ctx;
    (void)elapsed_ms;
    if (!s_api || !s_api->net_is_enabled) return;

    int net_up = s_api->net_is_enabled();
    if (!net_up) {
        /* Network bridge is OFF: release any passive listener/heap state cleanly */
        if (s_listener_id >= 0 || s_ssh_srv != 0 || s_net_held) {
            s5_ssh_debug_cleanup(s_api);
            s5_ssh_bt_deinit(s_api);
            if (s_ssh_srv && s_ssh_srv->sess.active) ssh_abort_session(s_ssh_srv);
            s_listener_id = -1;
            s_net_held    = 0u;
            netssh_free_srv();
            s_api->ui_invalidate();
        }
        if (s_net_enable && s_retry_left > 0u) {
            s_retry_left--;
            int rc = netssh_apply_state();
            if (rc == S5_NET_ERR_NO_DAEMON) {
                s_retry_left = 0u;
                s_net_enable = 0;
            }
        }
        return;
    }

    /* Network bridge is UP: auto-retry active hold or passively attach SSH when Wi-Fi is up */
    if (s_net_enable) {
        if (!s_net_held && s_retry_left > 0u) {
            s_retry_left--;
            int rc = netssh_apply_state();
            if (rc == S5_NET_ERR_NO_DAEMON) {
                s_retry_left = 0u;
                s_net_enable = 0;
            }
            return;
        }
        if (s_net_held && s_ssh_enable && s_listener_id < 0 && netssh_ensure_srv() == 0) {
            s_listener_id = s_api->net_tcp_listen((uint16_t)s_ssh_port,
                                                  netssh_on_accept, netssh_on_event, 0);
            if (s_listener_id >= 0) s_api->ui_invalidate();
        }
        return;
    }

    /* s_net_enable == 0: passively bind SSH as soon as Wi-Fi connects (when s_ssh_enable == 1) */
    if (s_ssh_enable && s_listener_id < 0) {
        S5NetStatus st;
        if (s_api->net_get_status(&st) == S5_NET_OK && st.linux_ready && st.wifi_up && st.ipv4_be != 0u) {
            if (netssh_ensure_srv() == 0) {
                s_listener_id = s_api->net_tcp_listen((uint16_t)s_ssh_port,
                                                      netssh_on_accept, netssh_on_event, 0);
                if (s_listener_id >= 0) s_api->ui_invalidate();
            }
        }
    }
}

/* ============================================================================
 * DevKit Control Center UI Callbacks (GB2312 L1 + ASCII only -> 0B font bloat)
 * ============================================================================ */

static int32_t ui_get_net_en(void *ctx)  { (void)ctx; return s_net_enable; }
static void    ui_set_net_en(void *ctx, int32_t v) {
    (void)ctx;
    s_net_enable = v ? 1 : 0;
    if (!s_net_enable) s5_ssh_bt_deinit(s_api);
    int rc = netssh_apply_state();
    if (s_net_enable && rc == S5_NET_ERR_NO_DAEMON) {
        /* Plain DEVKIT_BASE guard: roll back toggle & never save broken net_en=1 to KV */
        s_net_enable = 0;
        if (s_api->ui_show_dialog) {
            S5UiDialogSpec dlg = {
                .title       = "ssh.dlg.no_net.title",
                .message     = "ssh.dlg.no_net.msg",
                .btn_left    = "ssh.dlg.ok",
                .btn_right   = 0,
                .default_btn = 0u,
                .ctx         = 0,
                .on_result   = 0,
            };
            (void)s_api->ui_show_dialog(&dlg);
        } else {
            s_api->ui_toast("ssh.toast.no_net", 2200u);
        }
        s_api->ui_invalidate();
        return;
    }
    if (s_kv != S5_KV_INVALID_HANDLE) (void)s_api->kv_set_i32(s_kv, "net_en", s_net_enable);
    if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
    if (s_net_enable) {
        if (!s_net_held)
            s_api->ui_toast((rc == S5_NET_ERR_BUSY)
                            ? "ssh.toast.busy"
                            : "ssh.toast.net_fail", 1600u);
        else if (s_ssh_enable && s_listener_id < 0)
            s_api->ui_toast("ssh.toast.ssh_fail_net_on", 1600u);
        else
            s_api->ui_toast("ssh.toast.net_on", 1500u);
    } else {
        s_api->ui_toast((s_api->net_is_enabled && s_api->net_is_enabled())
                        ? "ssh.toast.off_held"
                        : "ssh.toast.net_off", 1500u);
    }
    s_api->ui_invalidate();
}

static int32_t ui_get_ssh_en(void *ctx)  { (void)ctx; return s_ssh_enable; }
static void    ui_set_ssh_en(void *ctx, int32_t v) {
    (void)ctx;
    s_ssh_enable = v ? 1 : 0;
    netssh_apply_state();
    if (s_kv != S5_KV_INVALID_HANDLE) (void)s_api->kv_set_i32(s_kv, "ssh_en", s_ssh_enable);
    if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
    if (s_net_enable && s_ssh_enable && s_listener_id < 0)
        s_api->ui_toast("ssh.toast.listen_fail", 1500u);
    s_api->ui_invalidate();
}

static int32_t ui_get_port(void *ctx)    { (void)ctx; return s_ssh_port; }
static void    ui_set_port(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 22) v = 22;
    if (v > 9999) v = 9999;
    if (v != s_ssh_port) {
        s_ssh_port = v;
        if (s_ssh_enable && (s_net_enable || s_listener_id >= 0)) {
            netssh_stop_listener();
            netssh_apply_state();
        }
        if (s_kv != S5_KV_INVALID_HANDLE) (void)s_api->kv_set_i32(s_kv, "port", s_ssh_port);
        if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
        s_api->ui_invalidate();
    }
}

static void ui_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    S5NetStatus st;
    int st_rc = s_api->net_get_status(&st);
    if (st_rc == S5_NET_ERR_NO_DAEMON) {
        netssh_append_str(buf, &pos, cap, S5_API_TR(s_api, "ssh.st.no_net"));
        return;
    }
    if (!s_net_enable) {
        if (s_ssh_enable && s_listener_id >= 0 && st_rc == S5_NET_OK && st.linux_ready &&
            st.wifi_up && st.ipv4_be != 0u) {
            netssh_append_ipv4(buf, &pos, cap, st.ipv4_be);
            netssh_append_str(buf, &pos, cap, ":");
            netssh_append_u32(buf, &pos, cap, (uint32_t)s_ssh_port);
            return;
        }
        if (s_api->net_is_enabled && s_api->net_is_enabled())
            netssh_append_str(buf, &pos, cap, S5_API_TR(s_api, "ssh.st.held"));
        else
            netssh_append_str(buf, &pos, cap, S5_API_TR(s_api, "ssh.st.off"));
        return;
    }
    if (st_rc != S5_NET_OK || !st.linux_ready) {
        netssh_append_str(buf, &pos, cap, S5_API_TR(s_api, "ssh.st.wait_cpu3"));
        return;
    }
    if (!st.wifi_up || st.ipv4_be == 0u) {
        netssh_append_str(buf, &pos, cap, S5_API_TR(s_api, "ssh.st.wait_wifi"));
        return;
    }
    if (!s_ssh_enable || s_listener_id < 0) {
        netssh_append_ipv4(buf, &pos, cap, st.ipv4_be);
        netssh_append_str(buf, &pos, cap, S5_API_TR(s_api, "ssh.st.ssh_idle"));
        return;
    }
    netssh_append_ipv4(buf, &pos, cap, st.ipv4_be);
    netssh_append_str(buf, &pos, cap, ":");
    netssh_append_u32(buf, &pos, cap, (uint32_t)s_ssh_port);
}

static void ui_fmt_stats(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    netssh_append_str(buf, &pos, cap, s_custom_pass
                      ? S5_API_TR(s_api, "ssh.stat.pass_custom")
                      : S5_API_TR(s_api, "ssh.stat.pass_def"));
    netssh_append_str(buf, &pos, cap, S5_API_TR(s_api, "ssh.stat.sess"));
    netssh_append_u32(buf, &pos, cap, s_ssh_srv ? s_ssh_srv->total_sessions : 0u);
    netssh_append_str(buf, &pos, cap, S5_API_TR(s_api, "ssh.stat.cmd"));
    netssh_append_u32(buf, &pos, cap, s_ssh_srv ? s_ssh_srv->cmd_count : 0u);
}

static void ui_reboot_dlg_cb(void *ctx, int32_t btn) {
    (void)ctx;
    if (btn == 1) {
        s_api->hw_cold_reboot();
    }
}

static void ui_action_reboot(void *ctx) {
    (void)ctx;
    S5UiDialogSpec dlg = {
        .title       = "ssh.dlg.reboot.title",
        .message     = "ssh.dlg.reboot.msg",
        .btn_left    = "ssh.dlg.cancel",
        .btn_right   = "ssh.dlg.reboot.ok",
        .default_btn = 0u,
        .ctx         = 0,
        .on_result   = ui_reboot_dlg_cb,
    };
    (void)s_api->ui_show_dialog(&dlg);
}

/* ============================================================================
 * Plugin Entry Point
 * ============================================================================ */

static void netssh_deinit(void) {
    if (!s_api) return;
    if (s_sync_timer != S5_SCHED_INVALID_HANDLE && s_api->sched_del_timer) {
        (void)s_api->sched_del_timer(s_sync_timer);
        s_sync_timer = S5_SCHED_INVALID_HANDLE;
    }
    (void)cmd_undo_all_patches(s_api);
    s5_ssh_debug_cleanup(s_api);
    netssh_stop_listener();
    netssh_free_srv();
    s5_ssh_bt_deinit(s_api);
    if (s_net_held) {
        s_net_held = 0u;
        (void)s_api->net_set_enabled(0);
    }
}

static S5CoreApi s_api_store;

static int netssh_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api = api;
    (void)S5_API_REG_TR(s_api, k_ssh_tr);
    s_listener_id = -1;
    s_net_held    = 0u;
    s_srv_inited  = 0u;
    s_ssh_srv     = 0;
    s_net_enable  = 0;
    s_ssh_enable  = 1;
    s_ssh_port    = SSH_DEFAULT_PORT;

    /* Load persisted settings from KV (zero crypto/hostkey overhead) */
    s_kv = api->kv_open_self();
    int32_t v = 0;
    if (s_kv != S5_KV_INVALID_HANDLE) {
        if (api->kv_get_i32(s_kv, "net_en", &v) == S5_KV_OK) s_net_enable = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "ssh_en", &v) == S5_KV_OK) s_ssh_enable = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "port", &v) == S5_KV_OK && v >= 22 && v <= 9999) s_ssh_port = v;
    }

    /* Register Luminol L1 Tab "网络调试" (GB2312 L1 only -> 0B font bloat) */
    S5UiHandle tab = api->ui_add_l1_tab("ssh.tab", FOURCC_NETSSH);
    if (tab != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it_net = {
            .plugin_fourcc = FOURCC_NETSSH, .item_id = 1u,
            .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "ssh.item.net_en",
            .get_val = ui_get_net_en, .set_val = ui_set_net_en,
        };
        S5UiItemSpec it_ssh = {
            .plugin_fourcc = FOURCC_NETSSH, .item_id = 2u,
            .kind = S5_UI_TOGGLE, .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "ssh.item.ssh_en",
            .get_val = ui_get_ssh_en, .set_val = ui_set_ssh_en,
        };
        S5UiItemSpec it_port = {
            .plugin_fourcc = FOURCC_NETSSH, .item_id = 3u,
            .kind = S5_UI_INT, .flags = S5_UI_FLAG_NONE,
            .label = "ssh.item.port",
            .int_min = 22, .int_max = 9999, .int_step = 1, .int_fast_step = 100,
            .get_val = ui_get_port, .set_val = ui_set_port,
        };
        S5UiItemSpec it_st = {
            .plugin_fourcc = FOURCC_NETSSH, .item_id = 4u,
            .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE,
            .label = "ssh.item.addr", .refresh_ms = 500u,
            .format_val = ui_fmt_status,
        };
        S5UiItemSpec it_stat = {
            .plugin_fourcc = FOURCC_NETSSH, .item_id = 5u,
            .kind = S5_UI_INFO, .flags = S5_UI_FLAG_LIVE,
            .label = "ssh.item.stats", .refresh_ms = 500u,
            .format_val = ui_fmt_stats,
        };
        S5UiItemSpec it_reb = {
            .plugin_fourcc = FOURCC_NETSSH, .item_id = 6u,
            .kind = S5_UI_ACTION, .flags = S5_UI_FLAG_NONE,
            .label = "ssh.item.reboot",
            .on_action = ui_action_reboot,
        };
        (void)api->ui_register_item(tab, &it_net);
        (void)api->ui_register_item(tab, &it_ssh);
        (void)api->ui_register_item(tab, &it_port);
        (void)api->ui_register_item(tab, &it_st);
        (void)api->ui_register_item(tab, &it_stat);
        (void)api->ui_register_item(tab, &it_reb);
    }

    /* Strictly zero overhead on boot when s_net_enable == 0 (BT listener attached only when enabled);
     * 500 ms sync timer passively attaches SSH once Core Wi-Fi connects (if s_ssh_enable == 1) and
     * retries transient cold-boot failures when s_net_enable == 1. */
    s_retry_left = s_net_enable ? 6u : 0u;
    if (s_net_enable) (void)netssh_apply_state();
    if (api->sched_add_timer) {
        s_sync_timer = api->sched_add_timer(500u, netssh_sync_timer_cb, 0);
    }

    api->trace_push('N');
    S5_API_LOG(api, "[netssh] init ok\n");
    return 0;
}

static void netssh_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    netssh_deinit();
}

static const S5PluginDesc g_netssh_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "netssh",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = netssh_on_register,
    .on_config_ready = 0,
    .on_deinit       = netssh_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_netssh_desc;
}
