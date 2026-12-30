/* Luminol Wireless Debug Server Plugin: netssh.s5p (S5P3 ABI v3, strict 8.3)
 *
 * Moved out of Stage-2 Core (reclaiming ~46 KiB of 256 KiB Core slot!) into
 * the 1,012 KiB relocatable RWX plugin arena with:
 *   - Default OFF -> strict 0 overhead (0 B heap, 0 sockets, 0 ICC kicks, 0 timer)
 *   - Core Hardware Pairing Key auth via S5SysSvc v5 (auth_verify_secret /
 *     auth_get_epoch) with optional A:\SSH.CFG / B:\SSH.CFG `pass=<pw>` override
 *   - Full S5Wire v2.0 command suite: file I/O, cam_info/set, mem inspect/patch,
 *     trace (8-frame Thumb-2 BT + 2x32B dump), bt_*, c3_sh, mod_*, hotrun
 *   - Built-in 3-core SMP CP14 Hardware Data Watchpoint engine (hwwp_add/status/
 *     read/del) via per-core RWX ARM32 shadow VBAR tables (zero redline writes!)
 *   - Self-unload/reload/push protection for netssh.s5p over itself
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define S5_SSH_FOURCC        0x4853534Eu /* "NSSH" */
#define S5_SSH_DEFAULT_PORT  2222
#define S5_SSH_TIMER_MS      20u

/* Bilingual EN/ZH translation table (strictly sorted by key for O(log N) lookup) */
static const S5TrEntry k_nssh_tr[] = {
    TRANSLATION("nssh.addr",           S5_LANG_EN, "Address"),
    TRANSLATION("nssh.addr",           S5_LANG_ZH, "连接地址"),
    TRANSLATION("nssh.cmd",            S5_LANG_EN, " Cmd:"),
    TRANSLATION("nssh.cmd",            S5_LANG_ZH, " 命令:"),
    TRANSLATION("nssh.dlg_reb_msg",    S5_LANG_EN, "Save config and cold-reboot camera?\nEnsure SD card is not in use."),
    TRANSLATION("nssh.dlg_reb_msg",    S5_LANG_ZH, "将保存配置并执行相机硬件冷重启\n请确保未在读写SD卡"),
    TRANSLATION("nssh.dlg_reb_ok",     S5_LANG_EN, "Reboot"),
    TRANSLATION("nssh.dlg_reb_ok",     S5_LANG_ZH, "重启"),
    TRANSLATION("nssh.dlg_reb_title",  S5_LANG_EN, "Confirm Cold Reboot"),
    TRANSLATION("nssh.dlg_reb_title",  S5_LANG_ZH, "确认冷重启"),
    TRANSLATION("nssh.en",             S5_LANG_EN, "Debug SSH (Plain)"),
    TRANSLATION("nssh.en",             S5_LANG_ZH, "调试服务(明文)"),
    TRANSLATION("nssh.idle",           S5_LANG_EN, " (SSH idle)"),
    TRANSLATION("nssh.idle",           S5_LANG_ZH, " (SSH未监听)"),
    TRANSLATION("nssh.key_auth",       S5_LANG_EN, "Pairing key"),
    TRANSLATION("nssh.key_auth",       S5_LANG_ZH, "配对密钥"),
    TRANSLATION("nssh.need_base",      S5_LANG_EN, "Requires DEVKIT_NET FW"),
    TRANSLATION("nssh.need_base",      S5_LANG_ZH, "需刷入DEVKIT_NET底座"),
    TRANSLATION("nssh.pass_custom",    S5_LANG_EN, "Custom pass"),
    TRANSLATION("nssh.pass_custom",    S5_LANG_ZH, "自定义口令"),
    TRANSLATION("nssh.port",           S5_LANG_EN, "Listen Port"),
    TRANSLATION("nssh.port",           S5_LANG_ZH, "监听端口"),
    TRANSLATION("nssh.reboot",         S5_LANG_EN, "Cold Reboot"),
    TRANSLATION("nssh.reboot",         S5_LANG_ZH, "相机冷重启"),
    TRANSLATION("nssh.sess",           S5_LANG_EN, " Sess:"),
    TRANSLATION("nssh.sess",           S5_LANG_ZH, " 会话:"),
    TRANSLATION("nssh.st_off",         S5_LANG_EN, "Off"),
    TRANSLATION("nssh.st_off",         S5_LANG_ZH, "未开启"),
    TRANSLATION("nssh.st_wait_cpu3",   S5_LANG_EN, "Starting CPU3..."),
    TRANSLATION("nssh.st_wait_cpu3",   S5_LANG_ZH, "正在启动CPU3..."),
    TRANSLATION("nssh.stats",          S5_LANG_EN, "Auth & Stats"),
    TRANSLATION("nssh.stats",          S5_LANG_ZH, "认证与统计"),
    TRANSLATION("nssh.tab",            S5_LANG_EN, "Debug SSH"),
    TRANSLATION("nssh.tab",            S5_LANG_ZH, "无线调试"),
    TRANSLATION("nssh.toast_busy",     S5_LANG_EN, "Network busy"),
    TRANSLATION("nssh.toast_busy",     S5_LANG_ZH, "网络忙"),
    TRANSLATION("nssh.toast_fail",     S5_LANG_EN, "Debug SSH start failed"),
    TRANSLATION("nssh.toast_fail",     S5_LANG_ZH, "调试服务启动失败"),
    TRANSLATION("nssh.toast_off",      S5_LANG_EN, "Debug SSH OFF (0 overhead)"),
    TRANSLATION("nssh.toast_off",      S5_LANG_ZH, "调试服务已关闭(0开销)"),
    TRANSLATION("nssh.toast_off_held", S5_LANG_EN, "Debug SSH OFF (Wi-Fi kept up)"),
    TRANSLATION("nssh.toast_off_held", S5_LANG_ZH, "调试服务已关(Wi-Fi保持)"),
    TRANSLATION("nssh.toast_on",       S5_LANG_EN, "Debug SSH enabled"),
    TRANSLATION("nssh.toast_on",       S5_LANG_ZH, "调试服务已开启"),
    TRANSLATION("nssh.wait_wifi",      S5_LANG_EN, "Ready / Connect Wi-Fi"),
    TRANSLATION("nssh.wait_wifi",      S5_LANG_ZH, "就绪 / 请先连接Wi-Fi"),
};

/* ========================= Plugin Core Bindings & Locks ========================= */

static S5CoreApi          s_api;
static const S5SysSvc    *s_sys   = 0;
static const S5SchedSvc  *s_sched = 0;
static const S5UiSvc     *s_ui    = 0;
static S5SchedHandle      s_timer_h = S5_SCHED_INVALID_HANDLE;

static volatile uint32_t  s_ctrl_lock        = 0u;
static volatile uint32_t  s_srv_lock         = 0u;
static volatile uint32_t  s_rt_users         = 0u;
static volatile uint32_t  s_reboot_requested = 0u;
static volatile uint8_t   s_config_ready     = 0u;
static volatile uint8_t   s_deinit           = 0u;

static inline void sshc_dmb(void) {
#ifndef S5_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
#endif
}

static inline void sshc_yield(uint32_t ms) {
    if (s_api.yield_ms) s_api.yield_ms(ms);
}

static void sshc_spin_lock(volatile uint32_t *lk) {
    uint32_t spins = 0u;
    while (__sync_lock_test_and_set(lk, 1u) != 0u) {
        if (++spins >= 64u) {
            spins = 0u;
            sshc_yield(1u);
        } else {
#ifndef S5_HOST_TEST
            __asm__ volatile("yield" ::: "memory");
#endif
        }
    }
    sshc_dmb();
}

static int sshc_spin_trylock(volatile uint32_t *lk) {
    if (__sync_lock_test_and_set(lk, 1u) != 0u)
        return 0;
    sshc_dmb();
    return 1;
}

static void sshc_spin_unlock(volatile uint32_t *lk) {
    sshc_dmb();
    __sync_lock_release(lk);
}

static inline void sshc_srv_lock(void)   { sshc_spin_lock(&s_srv_lock); }
static inline void sshc_srv_unlock(void) { sshc_spin_unlock(&s_srv_lock); }

static inline uint32_t sshc_tick_ms(void) {
    return (s_api.tick_ms) ? s_api.tick_ms() : 0u;
}

static int  sshc_rt_try_ref(void);
static void sshc_rt_unref(void);

#include "netssh_inc/s5_ssh_proto.h"
#include "netssh_inc/s5_ssh_cmds.h"

typedef struct {
    SshServer       srv;
    SshPatchesBox   patches;
    SshCmdOutBox    cmd_out;
    SshTraceRingBox trace_ring;
    SshWatchRingBox watch_ring;
    SshBtBufBox     bt_bufs;
} SshRuntimeSlab;

static SshRuntimeSlab *s_rt          = 0; /* Lazily allocated on s5_heap ONLY when ON */
static volatile int32_t s_ssh_enable = 0; /* Default OFF -> strict 0 overhead */
static volatile int32_t s_ssh_port   = S5_SSH_DEFAULT_PORT;
static int32_t          s_listener_id = -1;
static uint8_t          s_net_held    = 0u;
static uint8_t          s_srv_inited  = 0u;
static uint8_t          s_listening   = 0u;
static uint8_t          s_custom_pass = 0u;
static uint8_t          s_retry_left  = 0u;
static uint32_t         s_sync_acc_ms = 0u;
static char             s_cfg_pass[32];

typedef struct {
    uint32_t magic;       /* S5_SSH_FOURCC */
    uint32_t enabled;
    uint32_t port;
    uint32_t listening;
    uint32_t total_sess;
    uint32_t total_cmds;
    uint32_t hwwp_armed;
    uint32_t reserved;
} NetSshDiagState;

/* Exported for QEMU / DevLink telemetry inspection */
NetSshDiagState g_netssh_diag;

static inline void sshc_sync_diag(void) {
    g_netssh_diag.magic      = S5_SSH_FOURCC;
    g_netssh_diag.enabled    = (s_ssh_enable && s_net_held) ? 1u : 0u;
    g_netssh_diag.port       = (uint32_t)s_ssh_port;
    g_netssh_diag.listening  = (uint32_t)s_listening;
    g_netssh_diag.hwwp_armed = s_hwwp_ctl.armed_mask;
    if (s_rt) {
        g_netssh_diag.total_sess = s_rt->srv.total_sessions;
        g_netssh_diag.total_cmds = s_rt->srv.cmd_count;
    }
}

static inline void sshc_zero_secret(void *p, uint32_t n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0u;
}

static void sshc_append_str(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (s && *s && *pos + 1u < cap) buf[(*pos)++] = *s++;
    if (cap > 0u) buf[*pos] = '\0';
}

static void sshc_append_u32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = ssh_fmt_u32(tmp, v);
    for (uint32_t i = 0u; i < n && *pos + 1u < cap; ++i) buf[(*pos)++] = tmp[i];
    if (cap > 0u) buf[*pos] = '\0';
}

static void sshc_append_ipv4(char *buf, uint32_t *pos, uint32_t cap, uint32_t ip_be) {
    sshc_append_u32(buf, pos, cap, ip_be & 0xFFu);         sshc_append_str(buf, pos, cap, ".");
    sshc_append_u32(buf, pos, cap, (ip_be >> 8) & 0xFFu);  sshc_append_str(buf, pos, cap, ".");
    sshc_append_u32(buf, pos, cap, (ip_be >> 16) & 0xFFu); sshc_append_str(buf, pos, cap, ".");
    sshc_append_u32(buf, pos, cap, (ip_be >> 24) & 0xFFu);
}

static void sshc_invalidate_if_open(void) {
    if (s_ui && s_ui->is_open())
        s_ui->invalidate();
}

static void sshc_load_cfg_pass(void) {
    s_cfg_pass[0] = '\0';
    s_custom_pass = 0u;
    if (!s_api.file_read_all) return;

    static const char *const PATHS[2] = { "A:\\SSH.CFG", "B:\\SSH.CFG" };
    char buf[512];
    for (uint32_t d = 0u; d < 2u; ++d) {
        uint32_t got = 0u;
        if (s_api.file_read_all(PATHS[d], buf, (uint32_t)(sizeof(buf) - 1u), &got) == 0 && got > 5u) {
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
                        sshc_zero_secret(buf, (uint32_t)sizeof(buf));
                        return;
                    }
                }
                while (i < got && buf[i] != '\n') i++;
                if (i < got && buf[i] == '\n') i++;
            }
        }
    }
    sshc_zero_secret(buf, (uint32_t)sizeof(buf));
}

/* ========================= SshBackend -> Plugin CoreApi ======================== */

static int be_tcp_send(void *ctx, int32_t cid, const void *data, uint32_t len) {
    (void)ctx;
    return s_api.net_tcp_send ? s_api.net_tcp_send(cid, data, len) : -1;
}

static void be_tcp_close(void *ctx, int32_t cid) {
    (void)ctx;
    if (s_api.net_tcp_close) (void)s_api.net_tcp_close(cid);
}

static int be_file_open(void *ctx, const char *path, uint32_t wr, uint32_t *out_fd) {
    (void)ctx;
    if (!s_api.file_validate_83 || !s_api.file_open) return -1;
    if (s_api.file_validate_83(path) != 0) return -1;
    return s_api.file_open(path, wr ? S5_FOPEN_WRITE : S5_FOPEN_READ, out_fd);
}

static int be_file_read(void *ctx, uint32_t fd, void *dst, uint32_t len, uint32_t *out_r) {
    (void)ctx;
    if (!s_api.file_read) return -1;
    uint32_t got = s_api.file_read(fd, dst, len);
    if (out_r) *out_r = got;
    return 0;
}

static int be_file_write(void *ctx, uint32_t fd, const void *src, uint32_t len, uint32_t *out_w) {
    (void)ctx;
    if (!s_api.file_write) return -1;
    int rc = s_api.file_write(fd, src, len);
    if (out_w) *out_w = (rc == 0) ? len : 0u;
    return rc;
}

static int be_file_close(void *ctx, uint32_t fd) {
    (void)ctx;
    if (s_api.file_close) s_api.file_close(fd);
    return 0;
}

static int be_auth_verify(void *ctx, const char *input, uint32_t len,
                          const char *custom_secret, uint32_t *out_retry_sec) {
    (void)ctx;
    if (!s_api.auth_verify_secret) return -1;
    return s_api.auth_verify_secret(input, len, custom_secret, out_retry_sec);
}

static uint32_t be_auth_get_epoch(void *ctx) {
    (void)ctx;
    return s_api.auth_get_epoch ? s_api.auth_get_epoch() : 0u;
}

static SshRuntimeSlab *sshc_rt_acquire(void) {
    (void)__atomic_fetch_add(&s_rt_users, 1u, __ATOMIC_ACQ_REL);
    sshc_dmb();
    SshRuntimeSlab *rt = __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE);
    if (!rt) {
        (void)__atomic_fetch_sub(&s_rt_users, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    return rt;
}

static void sshc_rt_release(void) {
    (void)__atomic_fetch_sub(&s_rt_users, 1u, __ATOMIC_RELEASE);
}

static int sshc_rt_try_ref(void) {
    return (sshc_rt_acquire() != 0) ? 1 : 0;
}

static void sshc_rt_unref(void) {
    sshc_rt_release();
}

static void be_on_reboot(void *ctx) {
    (void)ctx;
    __atomic_store_n(&s_reboot_requested, 1u, __ATOMIC_RELEASE);
}

static void be_log_str(void *ctx, const char *msg) {
    (void)ctx;
    S5_API_LOG(&s_api, msg);
}

static int be_exec_ext(void *ctx, SshServer *srv, const char *verb, const char *arg, int from_shell) {
    (void)ctx;
    SshRuntimeSlab *rt = __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE);
    if (!rt) return 0;
    return s5_ssh_exec_ext(&s_api, srv, verb, arg, from_shell);
}

static void be_ext_on_data(void *ctx, SshServer *srv, const uint8_t *data, uint32_t len) {
    (void)ctx;
    s5_ssh_hr_on_data(&s_api, srv, data, len);
}

static void be_ext_on_eof(void *ctx, SshServer *srv) {
    (void)ctx;
    s5_ssh_hr_on_eof(&s_api, srv);
}

static void be_ext_on_abort(void *ctx, SshServer *srv) {
    (void)ctx;
    s5_ssh_hr_on_abort(&s_api, srv);
}

static void be_yield_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    sshc_yield(ms);
}

/* ========================= Runtime Slab Lifecycle ======================== */

static void sshc_bind_slab_boxes(SshRuntimeSlab *rt) {
    s_ssh_patches_box = rt ? &rt->patches    : 0;
    s_cmd_out_box     = rt ? &rt->cmd_out    : 0;
    __atomic_store_n(&s_trace_ring_box, rt ? &rt->trace_ring : (SshTraceRingBox *)0, __ATOMIC_RELEASE);
    s_watch_ring_box  = rt ? &rt->watch_ring : 0;
    s_ssh_bt_box      = rt ? &rt->bt_bufs    : 0;
}

static void sshc_reset_ring_counters(void) {
    s_trace_seq     = 0u;
    s_watch_seq     = 0u;
    for (uint32_t i = 0u; i < SSH_TRACE_MAX_SLOTS; ++i) {
        s_trace_slots[i].active  = 0u;
        s_trace_slots[i].next_fn = 0;
    }
    for (uint32_t i = 0u; i < SSH_WATCH_MAX_SLOTS; ++i)
        s_watch_slots[i].active = 0u;
    s_ssh_bt_dev_cnt = 0u;
    s_ssh_bt_hci_seq = 0u;
    s_ssh_bt_hdl     = -1;
}

static void sshc_stop_listener(void) {
    if (s_listener_id >= 0 && s_api.net_tcp_unlisten) {
        int32_t lid = s_listener_id;
        s_listener_id = -1;
        s_listening   = 0u;
        (void)s_api.net_tcp_unlisten(lid);
    }
    s_listening = 0u;
}

static void sshc_teardown_active(int release_net) {
    if (s_timer_h >= 0 && s_sched)
        (void)s_sched->set_timer_enabled(s_timer_h, 0);

    sshc_stop_listener();
    s5_ssh_bench_stop(&s_api);
    if (release_net) {
        int disarmed = s5_ssh_hwwp_disarm_all(&s_api, 1);
        if (!disarmed) {
            /* Retry once if a sibling core was momentarily busy */
            sshc_yield(20u);
            disarmed = s5_ssh_hwwp_disarm_all(&s_api, 1);
        }
        if (!disarmed)
            S5_API_LOG(&s_api, "[hwwp] WARN: partial core disarm during teardown (armed cores remain)\n");
    } else {
        (void)s5_ssh_hwwp_disarm_all(&s_api, 0);
    }

    SshRuntimeSlab *rt = __atomic_exchange_n(&s_rt, (SshRuntimeSlab *)0, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_srv_inited, 0u, __ATOMIC_RELEASE);
    sshc_dmb();

    int had_hooks = 0;
    if (rt) {
        s5_ssh_bt_deinit(&s_api);
        for (uint32_t i = 0u; i < SSH_TRACE_MAX_SLOTS; ++i) {
            if (s_trace_slots[i].active) { had_hooks = 1; break; }
        }
        sshc_srv_lock();
        s5_ssh_hr_on_abort(&s_api, &rt->srv);
        if (rt->srv.sess.active)
            ssh_abort_session(&rt->srv);
        s5_ssh_debug_cleanup(&s_api);
        sshc_srv_unlock();
    }
    if (had_hooks) sshc_yield(20u);

    __atomic_store_n(&s_trace_ring_box, (SshTraceRingBox *)0, __ATOMIC_RELEASE);
    sshc_dmb();

    uint32_t drained = 0u;
    for (uint32_t waited = 0u; waited < 500u; waited += 2u) {
        if (__atomic_load_n(&s_rt_users, __ATOMIC_ACQUIRE) == 0u &&
            __atomic_load_n(&s_trace_ring_users, __ATOMIC_ACQUIRE) == 0u) {
            drained = 1u;
            break;
        }
        sshc_yield(2u);
    }

    if (rt) {
        if (drained) {
            sshc_bind_slab_boxes(0);
            sshc_zero_secret(rt->srv.password, (uint32_t)sizeof(rt->srv.password));
            if (s_api.heap_free) s_api.heap_free(rt);
        } else {
            /* Keep boxes/slab intact if a foreign core is still draining */
            __atomic_store_n(&s_rt, rt, __ATOMIC_RELEASE);
        }
    }
    if (drained) {
        sshc_reset_ring_counters();
        if (s_net_held && release_net && s_api.net_set_enabled) {
            s_net_held = 0u;
            (void)s_api.net_set_enabled(0);
        } else if (!release_net) {
            s_net_held = 0u;
        }
        if (!s_api.net_is_enabled || !s_api.net_is_enabled())
            s5_ssh_bench_reclaim_phys(&s_api);
    }
    sshc_sync_diag();
}

static int sshc_ensure_slab(void) {
    SshRuntimeSlab *rt = __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE);
    if (!rt) {
        if (!s_api.heap_alloc) return -1;
        rt = (SshRuntimeSlab *)s_api.heap_alloc((uint32_t)sizeof(SshRuntimeSlab), 64u);
        if (!rt) return -1;
        ssh_memset(rt, 0u, (uint32_t)sizeof(SshRuntimeSlab));
        sshc_bind_slab_boxes(rt);
        sshc_dmb();
        __atomic_store_n(&s_rt, rt, __ATOMIC_RELEASE);
    }
    if (!__atomic_load_n(&s_srv_inited, __ATOMIC_ACQUIRE)) {
        SshBackend be;
        ssh_memset(&be, 0u, (uint32_t)sizeof(SshBackend));
        be.ctx            = 0;
        be.tcp_send       = be_tcp_send;
        be.tcp_close      = be_tcp_close;
        be.file_open      = be_file_open;
        be.file_read      = be_file_read;
        be.file_write     = be_file_write;
        be.file_close     = be_file_close;
        be.on_reboot      = be_on_reboot;
        be.log_str        = be_log_str;
        be.exec_ext       = be_exec_ext;
        be.ext_on_data    = be_ext_on_data;
        be.ext_on_eof     = be_ext_on_eof;
        be.ext_on_abort   = be_ext_on_abort;
        be.yield_ms       = be_yield_ms;
        be.auth_verify    = be_auth_verify;
        be.auth_get_epoch = be_auth_get_epoch;
        sshc_srv_lock();
        ssh_server_init(&rt->srv, &be, s_cfg_pass);
        sshc_srv_unlock();
        __atomic_store_n(&s_srv_inited, 1u, __ATOMIC_RELEASE);
    }
    return 0;
}

/* ========================= s5_net TCP Callbacks ========================== */

static void sshc_on_accept(void *ctx, int32_t lid, int32_t cid, uint32_t peer_ip_be, uint16_t peer_port) {
    (void)ctx; (void)lid; (void)peer_ip_be; (void)peer_port;
    SshRuntimeSlab *rt = sshc_rt_acquire();
    if (!rt || !__atomic_load_n(&s_srv_inited, __ATOMIC_ACQUIRE)) {
        if (rt) sshc_rt_release();
        if (s_api.net_tcp_close) (void)s_api.net_tcp_close(cid);
        return;
    }
    sshc_srv_lock();
    if (rt->srv.sess.active && rt->srv.sess.conn_id != cid) {
        if (s_api.net_tcp_close) (void)s_api.net_tcp_close(rt->srv.sess.conn_id);
        ssh_server_on_close(&rt->srv, rt->srv.sess.conn_id);
    }
    ssh_server_on_accept(&rt->srv, cid);
    sshc_srv_unlock();
    sshc_rt_release();
}

static void sshc_on_tcp_event(void *ctx, int32_t cid, uint32_t ev_type, const uint8_t *data, uint32_t len) {
    (void)ctx;
    SshRuntimeSlab *rt = sshc_rt_acquire();
    if (!rt || !__atomic_load_n(&s_srv_inited, __ATOMIC_ACQUIRE)) {
        if (rt) sshc_rt_release();
        if (ev_type == S5_NET_EV_DATA && s_api.net_tcp_close)
            (void)s_api.net_tcp_close(cid);
        return;
    }
    if (ev_type == S5_NET_EV_DATA) {
        sshc_srv_lock();
        ssh_server_on_data(&rt->srv, cid, data, len);
        sshc_srv_unlock();
    } else if (ev_type == S5_NET_EV_CLOSED) {
        sshc_srv_lock();
        ssh_server_on_close(&rt->srv, cid);
        sshc_srv_unlock();
    }
    sshc_rt_release();
}

static int32_t sshc_start_listener(void) {
    if (!s_api.net_tcp_listen) return S5_NET_ERR_DISABLED;
    sshc_stop_listener();
    int32_t lid = s_api.net_tcp_listen((uint16_t)s_ssh_port, sshc_on_accept, sshc_on_tcp_event, 0);
    if (lid >= 0) {
        s_listener_id = lid;
        s_listening   = 1u;
    }
    sshc_sync_diag();
    return lid;
}

static int sshc_apply_state(void) {
    if (!s_ssh_enable) {
        sshc_teardown_active(1);
        return S5_NET_OK;
    }
    if (!s_api.net_set_enabled || !s_api.net_is_enabled)
        return S5_NET_ERR_DISABLED;

    sshc_load_cfg_pass();
    if (sshc_ensure_slab() != 0)
        return S5_NET_ERR_FULL;

    if (s_rt) {
        sshc_srv_lock();
        ssh_memset(s_rt->srv.password, 0u, (uint32_t)sizeof(s_rt->srv.password));
        ssh_memcpy(s_rt->srv.password, s_cfg_pass, (uint32_t)sizeof(s_rt->srv.password));
        sshc_srv_unlock();
    }

    if (!s_net_held) {
        int nrc = s_api.net_set_enabled(1);
        if (nrc != S5_NET_OK) {
            sshc_teardown_active(0);
            return nrc;
        }
        s_net_held = 1u;
    }
    s5_ssh_bt_init(&s_api);

    if (s_listener_id < 0) {
        int32_t lid = sshc_start_listener();
        if (lid < 0) {
            sshc_teardown_active(1);
            return lid;
        }
    }
    if (s_timer_h >= 0 && s_sched)
        (void)s_sched->set_timer_enabled(s_timer_h, 1);
    sshc_sync_diag();
    return S5_NET_OK;
}

static int netssh_set_enabled(int enable) {
    int want = enable ? 1 : 0;
    sshc_spin_lock(&s_ctrl_lock);
    if (want == s_ssh_enable && (!want || (s_net_held && s_listener_id >= 0))) {
        sshc_spin_unlock(&s_ctrl_lock);
        return S5_NET_OK;
    }
    s_ssh_enable = want;
    int rc = sshc_apply_state();
    if (want && rc != S5_NET_OK) {
        if (!s_net_held) s_ssh_enable = 0;
        sshc_sync_diag();
        sshc_spin_unlock(&s_ctrl_lock);
        return rc;
    }
    sshc_sync_diag();
    sshc_spin_unlock(&s_ctrl_lock);
    return S5_NET_OK;
}

static int netssh_set_port(int32_t port) {
    if (port < 22 || port > 9999) return -1;
    sshc_spin_lock(&s_ctrl_lock);
    if (port == s_ssh_port) {
        sshc_spin_unlock(&s_ctrl_lock);
        return 0;
    }
    s_ssh_port = port;
    if (s_ssh_enable && s_net_held) {
        int32_t lid = sshc_start_listener();
        if (lid < 0) {
            sshc_spin_unlock(&s_ctrl_lock);
            return lid;
        }
    }
    sshc_sync_diag();
    sshc_spin_unlock(&s_ctrl_lock);
    return 0;
}

/* ========================= Scheduler Timer (20 ms, OUTSIDE s5_net_poll!) ========================= */

static void netssh_on_timer(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    if (s_deinit) return;

    if (!s_ssh_enable && !s_net_held &&
        !__atomic_load_n(&s_rt, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_reboot_requested, __ATOMIC_ACQUIRE))
        return;

    /* Deferred cold reboot strictly OUTSIDE s5_net_poll() */
    if (__atomic_exchange_n(&s_reboot_requested, 0u, __ATOMIC_ACQ_REL) != 0u) {
        S5_API_LOG(&s_api, "[ssh] executing safe cold reboot\n");
        sshc_yield(200u);
        if (s_api.hw_cold_reboot) s_api.hw_cold_reboot();
        return;
    }

    /* Deferred mod_unload / mod_reload / mod_push / hotrun strictly OUTSIDE s5_net_poll() */
    if (__sync_lock_test_and_set(&s_hr_poll_busy, 1u) == 0u) {
        SshRuntimeSlab *rt = sshc_rt_acquire();
        if (rt && __atomic_load_n(&s_srv_inited, __ATOMIC_ACQUIRE)) {
            s5_ssh_hr_poll_deferred(&s_api, &rt->srv);
            sshc_srv_lock();
            ssh_server_tick(&rt->srv);
            s5_ssh_watch_tick();
            sshc_srv_unlock();
        }
        if (rt) sshc_rt_release();
        __sync_lock_release(&s_hr_poll_busy);
    }

    /* Auto-disarm CP14 watchpoints immediately if power-off starts (under s_ctrl_lock -> s_hwwp_lock) */
#ifndef S5_HOST_TEST
    if (__atomic_load_n(&s_hwwp_ctl.armed_mask, __ATOMIC_ACQUIRE) != 0u &&
        *(const volatile uint32_t *)(uintptr_t)0x08AA1130u != 0u) {
        if (sshc_spin_trylock(&s_ctrl_lock)) {
            (void)s5_ssh_hwwp_disarm_all(&s_api, 0);
            sshc_spin_unlock(&s_ctrl_lock);
        }
    }
#endif

    if (!sshc_spin_trylock(&s_ctrl_lock))
        return;
    s_sync_acc_ms += S5_SSH_TIMER_MS;
    if (s_sync_acc_ms < 500u) {
        sshc_spin_unlock(&s_ctrl_lock);
        return;
    }
    s_sync_acc_ms = 0u;

    int do_inval = 0;
    if (s_ssh_enable && !s_net_held) {
        if (s_retry_left > 0u) {
            s_retry_left--;
            int rc = sshc_apply_state();
            if (rc == S5_NET_ERR_NO_DAEMON || rc == S5_NET_OK || s_retry_left == 0u) {
                if (rc != S5_NET_OK) s_ssh_enable = 0;
                s_retry_left = 0u;
                do_inval = 1;
            }
        }
    } else if (s_net_held && s_api.net_is_enabled && !s_api.net_is_enabled()) {
        sshc_teardown_active(0);
        s_ssh_enable = 0;
        do_inval = 1;
    } else if (s_ssh_enable && s_net_held && s_listener_id < 0 && __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE)) {
        (void)sshc_start_listener();
    }
    sshc_sync_diag();
    sshc_spin_unlock(&s_ctrl_lock);
    if (do_inval)
        sshc_invalidate_if_open();
}

static void netssh_boot_enable_job(void *ctx) {
    (void)ctx;
    if (s_deinit || !s_ssh_enable) return;
    sshc_spin_lock(&s_ctrl_lock);
    s_retry_left  = 6u;
    s_sync_acc_ms = 500u;
    if (s_timer_h >= 0 && s_sched)
        (void)s_sched->set_timer_enabled(s_timer_h, 1);
    sshc_spin_unlock(&s_ctrl_lock);
}

/* ========================= UI Callbacks ========================= */

static int32_t ui_get_ssh_en(void *ctx) {
    (void)ctx;
    return s_ssh_enable ? 1 : 0;
}

static void ui_set_ssh_en(void *ctx, int32_t v) {
    (void)ctx;
    int want = v ? 1 : 0;
    if (!s_config_ready) {
        s_ssh_enable = want;
        sshc_sync_diag();
        return;
    }
    int rc = netssh_set_enabled(want);
    if (rc == S5_NET_OK) {
        if (s_ui && s_ui->is_open()) {
            const char *msg = want ? "nssh.toast_on"
                                   : ((s_api.net_is_enabled && s_api.net_is_enabled())
                                      ? "nssh.toast_off_held" : "nssh.toast_off");
            s_ui->toast(msg, 1600u);
        }
    } else if (s_ui && s_ui->is_open()) {
        const char *msg = (rc == S5_NET_ERR_NO_DAEMON) ? "nssh.need_base"
                        : (rc == S5_NET_ERR_BUSY)      ? "nssh.toast_busy"
                        : "nssh.toast_fail";
        s_ui->toast(msg, 2200u);
    }
    sshc_invalidate_if_open();
}

static int32_t ui_get_ssh_port(void *ctx) {
    (void)ctx;
    return s_ssh_port;
}

static void ui_set_ssh_port(void *ctx, int32_t v) {
    (void)ctx;
    if (!s_config_ready) {
        if (v >= 22 && v <= 9999) s_ssh_port = v;
        return;
    }
    (void)netssh_set_port(v);
    sshc_invalidate_if_open();
}

static void ui_fmt_ssh_addr(void *ctx, char *out, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    out[0] = '\0';
    if (!s_ssh_enable || !s_api.net_get_status) {
        sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, "nssh.st_off"));
        return;
    }
    S5NetStatus st;
    int st_rc = s_api.net_get_status(&st);
    if (st_rc == S5_NET_ERR_NO_DAEMON) {
        sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, "nssh.need_base"));
        return;
    }
    if (st_rc != S5_NET_OK || !st.linux_ready) {
        sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, "nssh.st_wait_cpu3"));
        return;
    }
    if (st.wifi_up && st.ipv4_be != 0u) {
        sshc_append_ipv4(out, &p, cap, st.ipv4_be);
        sshc_append_str(out, &p, cap, ":");
        sshc_append_u32(out, &p, cap, (uint32_t)s_ssh_port);
        if (!s_listening)
            sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, "nssh.idle"));
    } else {
        sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, "nssh.wait_wifi"));
    }
}

static void ui_fmt_ssh_stats(void *ctx, char *out, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    out[0] = '\0';
    SshRuntimeSlab *rt = sshc_rt_acquire();
    if (!s_ssh_enable || !rt) {
        if (rt) sshc_rt_release();
        sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, "nssh.st_off"));
        return;
    }
    uint32_t sess = rt->srv.total_sessions;
    uint32_t cmds = rt->srv.cmd_count;
    sshc_rt_release();
    sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, s_custom_pass ? "nssh.pass_custom" : "nssh.key_auth"));
    sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, "nssh.sess"));
    sshc_append_u32(out, &p, cap, sess);
    sshc_append_str(out, &p, cap, S5_UI_TR(s_ui, "nssh.cmd"));
    sshc_append_u32(out, &p, cap, cmds);
}

static void ui_reboot_dlg_cb(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (btn_idx == 1 && s_api.hw_cold_reboot)
        s_api.hw_cold_reboot();
}

static void ui_action_reboot(void *ctx) {
    (void)ctx;
    if (!s_ui) return;
    S5UiDialogSpec dlg = {
        .title       = "nssh.dlg_reb_title",
        .message     = "nssh.dlg_reb_msg",
        .btn_left    = "CORE.cancel",
        .btn_right   = "nssh.dlg_reb_ok",
        .default_btn = 0u,
        .ctx         = 0,
        .on_result   = ui_reboot_dlg_cb,
    };
    (void)s_ui->show_dialog(&dlg);
}

/* ========================= Plugin Lifecycle (ABI v3 S5P3) ========================= */

static int netssh_on_register(const S5PluginCtx *ctx) {
    if (!ctx || s5_plugin_bind_api(ctx, &s_api) != 0)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   5u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    if (!s_sys || !s_sched || !s_ui ||
        !s_api.auth_verify_secret || !s_api.auth_get_epoch || !s_api.log_read_linear)
        return -2;

    s_ctrl_lock        = 0u;
    s_srv_lock         = 0u;
    s_rt_users         = 0u;
    s_reboot_requested = 0u;
    s_config_ready     = 0u;
    s_deinit           = 0u;
    s_rt               = 0;
    s_ssh_enable       = 0; /* Default OFF -> strict 0 overhead */
    s_ssh_port         = S5_SSH_DEFAULT_PORT;
    s_listener_id      = -1;
    s_net_held         = 0u;
    s_srv_inited       = 0u;
    s_listening        = 0u;
    s_custom_pass      = 0u;
    s_retry_left       = 0u;
    s_sync_acc_ms      = 0u;
    s_cfg_pass[0]      = '\0';
    ssh_memset(&s_hwwp_ctl, 0u, (uint32_t)sizeof(s_hwwp_ctl));
    s5_ssh_bench_init();
    ssh_memset(&g_netssh_diag, 0u, (uint32_t)sizeof(g_netssh_diag));
    sshc_reset_ring_counters();

    (void)S5_UI_REG_TR(s_ui, k_nssh_tr);

    S5UiHandle l1 = s_ui->add_l1_tab("nssh.tab", S5_SSH_FOURCC);
    if (l1 < 0)
        return -10;

    static const S5UiItemSpec items[5] = {
        {
            .plugin_fourcc = S5_SSH_FOURCC,
            .item_id       = 0x401u,
            .kind          = S5_UI_TOGGLE,
            .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label         = "nssh.en",
            .get_val       = ui_get_ssh_en,
            .set_val       = ui_set_ssh_en,
        },
        {
            .plugin_fourcc = S5_SSH_FOURCC,
            .item_id       = 0x402u,
            .kind          = S5_UI_INT,
            .flags         = S5_UI_FLAG_PERSIST,
            .label         = "nssh.port",
            .int_min       = 22,
            .int_max       = 9999,
            .int_step      = 1,
            .int_fast_step = 100,
            .get_val       = ui_get_ssh_port,
            .set_val       = ui_set_ssh_port,
        },
        {
            .plugin_fourcc = S5_SSH_FOURCC,
            .item_id       = 0x403u,
            .kind          = S5_UI_INFO,
            .flags         = S5_UI_FLAG_LIVE,
            .label         = "nssh.addr",
            .refresh_ms    = 500u,
            .format_val    = ui_fmt_ssh_addr,
        },
        {
            .plugin_fourcc = S5_SSH_FOURCC,
            .item_id       = 0x404u,
            .kind          = S5_UI_INFO,
            .flags         = S5_UI_FLAG_LIVE,
            .label         = "nssh.stats",
            .refresh_ms    = 500u,
            .format_val    = ui_fmt_ssh_stats,
        },
        {
            .plugin_fourcc = S5_SSH_FOURCC,
            .item_id       = 0x405u,
            .kind          = S5_UI_ACTION,
            .flags         = S5_UI_FLAG_NONE,
            .label         = "nssh.reboot",
            .on_action     = ui_action_reboot,
        },
    };
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -11 - (int)i;
    }

    s_timer_h = s_sched->add_timer(S5_SSH_TIMER_MS, netssh_on_timer, 0);
    if (s_timer_h < 0)
        return -20;
    (void)s_sched->set_timer_enabled(s_timer_h, 0);

    sshc_sync_diag();
    s_sys->trace_push('N');
    S5_SYS_LOG(s_sys, "[netssh] plugin ready (default OFF, hwwp SMP enabled)\n");
    return 0;
}

static void netssh_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    sshc_dmb();
    s_config_ready = 1u;
    sshc_dmb();
    if (s_ssh_enable && s_sched)
        (void)s_sched->post_deferred(0u, S5_SCHED_PRIO_LOW, netssh_boot_enable_job, 0);
}

static void netssh_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinit = 1u;
    sshc_dmb();

    if (reason == S5_DEINIT_UNLOAD) {
        sshc_spin_lock(&s_ctrl_lock);
        s_retry_left  = 0u;
        s_sync_acc_ms = 0u;
        __atomic_store_n(&s_reboot_requested, 0u, __ATOMIC_RELEASE);
        sshc_teardown_active(1);
        s_ssh_enable = 0;
        if (s_timer_h >= 0 && s_sched) {
            (void)s_sched->del_timer(s_timer_h);
            s_timer_h = S5_SCHED_INVALID_HANDLE;
        }
        sshc_zero_secret(s_cfg_pass, (uint32_t)sizeof(s_cfg_pass));
        sshc_sync_diag();
        sshc_spin_unlock(&s_ctrl_lock);
    } else {
        /* S5_DEINIT_POWER_OFF (dram_sleep): 0 ms pure-RAM teardown only! */
        SshRuntimeSlab *rt = __atomic_exchange_n(&s_rt, (SshRuntimeSlab *)0, __ATOMIC_ACQ_REL);
        __atomic_store_n(&s_trace_ring_box, (SshTraceRingBox *)0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_srv_inited, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_reboot_requested, 0u, __ATOMIC_RELEASE);
        sshc_dmb();
        s5_ssh_hwwp_poweroff();
        s5_ssh_bench_poweroff();
        if (rt)
            s5_ssh_debug_cleanup_ex(&s_api, 1);
        s5_ssh_hr_poweroff_reset();
        sshc_zero_secret(s_cfg_pass, (uint32_t)sizeof(s_cfg_pass));
        s_timer_h = S5_SCHED_INVALID_HANDLE;
    }
}

static const S5PluginDesc g_netssh_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "netssh",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = netssh_on_register,
    .on_config_ready = netssh_on_config_ready,
    .on_deinit       = netssh_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_netssh_desc;
}
