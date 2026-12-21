/* Luminol Core Built-In Wireless Debug Server (S5Wire v2.0, Default OFF)
 *
 * Lives inside Stage-2 Core (A:\S5_DK.BIN) under the unified "Network" (网络)
 * Control Center L1 tab -> "Debug SSH" (无线调试) L2 sub-tab:
 *   - Default OFF -> strict 0 overhead (0 B heap, 0 sockets, 0 ICC kicks, 0 SHM touches)
 *   - All heavy state (SshServer + patches/trace/watch/BT rings + S5CoreApi) is lazily
 *     allocated on s5_heap ONLY when enabled and freed immediately when disabled!
 *   - Transport: CLEARTEXT S5Wire v2.0 TCP (:2222) intended ONLY for standalone camera AP
 *     or trusted local LAN debug, guarded by constant-time token auth ("lumixs5" or A:\SSH.CFG)
 *     + global cross-session lockout backoff.
 *   - Full command suite: files, cam_info/set, memory inspect/patch (redline guarded),
 *     trace/watch/call, bt_*, c3_sh (CPU3 Linux bash), mod_* (all .s5p plugins), hotrun.
 */
#include "s5_ssh_core.h"
#include "s5_plugin_abi.h"
#include "common/s5_bits.h"
#include "s5_sdk.h"
#include "s5_sync.h"
#include "s5_kv_abi.h"
#include "s5_ui_abi.h"
#include "s5_wifi_ui.h"

/* SMP control/session locks & runtime refcount shared with s5_ssh_inc/ headers.
 * Strict lock hierarchy: s_ctrl_lock -> s_srv_lock -> s_net.tx_lock (NEVER reversed!). */
static S5TaskMutex       s_ctrl_lock        = S5_TASK_MUTEX_INIT;
static S5TaskMutex       s_srv_lock         = S5_TASK_MUTEX_INIT;
static volatile uint32_t s_rt_users         = 0u;
static volatile uint32_t s_reboot_requested = 0u;

static int  sshc_rt_try_ref(void);
static void sshc_rt_unref(void);
static inline void sshc_srv_lock(void)   { s5_mutex_lock(&s_srv_lock); }
static inline void sshc_srv_unlock(void) { s5_mutex_unlock(&s_srv_lock); }

#include "s5_ssh_inc/s5_ssh_proto.h"
#include "s5_ssh_inc/s5_ssh_cmds.h"

#define S5_SSH_FOURCC        0x4853534Eu /* "NSSH" */
#define S5_SSH_DEFAULT_PORT  2222
#define S5_SSH_DEFAULT_PASS  "lumixs5"
#define S5_SSH_KV_EN         "ssh.en"
#define S5_SSH_KV_PORT       "ssh.port"

typedef struct {
    SshServer       srv;
    S5CoreApi       api;
    SshPatchesBox   patches;
    SshCmdOutBox    cmd_out;
    SshTraceRingBox trace_ring;
    SshWatchRingBox watch_ring;
    SshBtBufBox     bt_bufs;
} SshRuntimeSlab;

static SshRuntimeSlab *s_rt          = 0; /* Lazily allocated via s5_heap ONLY when ON */
static S5KvHandle      s_ssh_kv      = S5_KV_INVALID_HANDLE;
static int32_t         s_ssh_enable  = 0; /* Default OFF -> strict 0 overhead! */
static int32_t         s_ssh_port    = S5_SSH_DEFAULT_PORT;
static int32_t         s_listener_id = -1;
static uint8_t         s_net_held    = 0u;
static uint8_t         s_srv_inited  = 0u;
static uint8_t         s_listening   = 0u;
static uint8_t         s_custom_pass = 0u;
static uint8_t         s_retry_left  = 0u;
static uint32_t        s_sync_acc_ms = 0u;
static char            s_cfg_pass[32];

/* ========================= TINY FORMAT HELPERS =========================== */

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
    if (s5_ui_is_open())
        s5_ui_invalidate();
}

static void sshc_cold_reboot(void) {
    const S5SysSvc *sys = (const S5SysSvc *)s5_service_query(S5_SVC_SYS, 1u);
    if (sys && sys->hw_cold_reboot) {
        sys->hw_cold_reboot();
    }
}

static void sshc_load_cfg_pass(void) {
    const char *def = S5_SSH_DEFAULT_PASS;
    uint32_t n = 0u;
    while (def[n] && n + 1u < sizeof(s_cfg_pass)) { s_cfg_pass[n] = def[n]; n++; }
    s_cfg_pass[n] = '\0';
    s_custom_pass = 0u;

    static const char *const PATHS[2] = { "A:\\SSH.CFG", "B:\\SSH.CFG" };
    char buf[512];
    for (uint32_t d = 0u; d < 2u; ++d) {
        uint32_t got = 0u;
        if (s5_file_read_all(PATHS[d], buf, (uint32_t)(sizeof(buf) - 1u), &got) == 0 && got > 5u) {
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

/* ========================= SshBackend -> Core SDK ======================== */

static int be_tcp_send(void *ctx, int32_t cid, const void *data, uint32_t len) {
    (void)ctx;
    return s5_net_tcp_send(cid, data, len);
}

static void be_tcp_close(void *ctx, int32_t cid) {
    (void)ctx;
    (void)s5_net_tcp_close(cid);
}

static int be_file_open(void *ctx, const char *path, uint32_t wr, uint32_t *out_fd) {
    (void)ctx;
    if (s5_file_validate_83(path) != 0) return -1;
    return s5_file_open(path, wr ? S5_FOPEN_WRITE : S5_FOPEN_READ, out_fd);
}

static int be_file_read(void *ctx, uint32_t fd, void *dst, uint32_t len, uint32_t *out_r) {
    (void)ctx;
    uint32_t got = s5_file_stream_read(fd, dst, len);
    if (out_r) *out_r = got;
    return 0;
}

static int be_file_write(void *ctx, uint32_t fd, const void *src, uint32_t len, uint32_t *out_w) {
    (void)ctx;
    int rc = s5_file_stream_write(fd, src, len);
    if (out_w) *out_w = (rc == 0) ? len : 0u;
    return rc;
}

static int be_file_close(void *ctx, uint32_t fd) {
    (void)ctx;
    s5_file_stream_close(fd);
    return 0;
}

static SshRuntimeSlab *sshc_rt_acquire(void) {
    (void)__atomic_fetch_add(&s_rt_users, 1u, __ATOMIC_ACQ_REL);
    s5_dmb_sy();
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
    /* Defer actual core_cold_reboot() until sshc_on_event(TICK) releases s_srv_lock & s_rt_users */
    __atomic_store_n(&s_reboot_requested, 1u, __ATOMIC_RELEASE);
}

static void be_log_str(void *ctx, const char *msg) {
    (void)ctx;
    S5_LOG(msg);
}

static int be_exec_ext(void *ctx, SshServer *srv, const char *verb, const char *arg, int from_shell) {
    SshRuntimeSlab *rt = (SshRuntimeSlab *)ctx;
    if (!rt) return 0;
    return s5_ssh_exec_ext(&rt->api, srv, verb, arg, from_shell);
}

static void be_ext_on_data(void *ctx, SshServer *srv, const uint8_t *data, uint32_t len) {
    SshRuntimeSlab *rt = (SshRuntimeSlab *)ctx;
    if (!rt) return;
    s5_ssh_hr_on_data(&rt->api, srv, data, len);
}

static void be_ext_on_eof(void *ctx, SshServer *srv) {
    SshRuntimeSlab *rt = (SshRuntimeSlab *)ctx;
    if (!rt) return;
    s5_ssh_hr_on_eof(&rt->api, srv);
}

static void be_ext_on_abort(void *ctx, SshServer *srv) {
    SshRuntimeSlab *rt = (SshRuntimeSlab *)ctx;
    if (!rt) return;
    s5_ssh_hr_on_abort(&rt->api, srv);
}

static void be_yield_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    s5_yield_ms(ms);
}

/* ========================= RUNTIME SLAB LIFECYCLE ======================== */

static void sshc_bind_core_api(S5CoreApi *out) {
    S5PluginCtx pctx;
    pctx.abi_major          = S5_PLUGIN_ABI_MAJOR;
    pctx.abi_minor          = S5_PLUGIN_ABI_MINOR;
    pctx.plugin_slot        = -1;
    pctx.plugin_name        = "core_ssh";
    pctx.query_service      = s5_service_query;
    pctx.register_service   = 0;
    pctx.unregister_service = 0;

    if (s5_plugin_bind_api(&pctx, out) == 0)
        return;

    /* Fallback for minimal host unit tests where core_register_services() was not called */
    ssh_memset(out, 0u, (uint32_t)sizeof(*out));
    out->abi_major           = S5_PLUGIN_ABI_MAJOR;
    out->struct_size         = (uint32_t)sizeof(*out);
    out->hook_bl             = s5_hook_bl;
    out->hook_inline         = s5_hook_inline;
    out->hook_remove         = s5_hook_remove;
    out->hook_active_count   = s5_hook_active_count;
    out->hook_heal_stale_bl  = s5_hook_heal_stale_bl;
    out->dcache_clean        = s5_dcache_clean;
    out->dcache_clean_inv    = s5_dcache_clean_inv;
    out->icache_sync_smp     = s5_icache_sync_smp;
    out->yield_ms            = s5_yield_ms;
    out->tick_ms             = s5_sys_tick_ms;
    out->log_str             = s5_log_str;
    out->log_is_enabled      = s5_log_is_enabled;
    out->log_flush           = s5_log_flush_sd;
    out->fw_sha256           = s5_fw_sha256;
    out->hw_cold_reboot      = sshc_cold_reboot;
#ifndef S5_HOST_TEST
    out->plugin_hot_load     = s5_plugin_hot_load;
    out->plugin_unload       = s5_plugin_unload;
    out->plugin_hot_run      = s5_plugin_hot_run;
    out->plugin_get_ledger   = s5_plugin_get_ledger;
#endif
    out->ui_tr               = s5_ui_tr;
    out->file_read_all       = s5_file_read_all;
    out->file_write_all      = s5_file_write_all;
    out->file_open           = s5_file_open;
    out->file_read           = s5_file_stream_read;
    out->file_write          = s5_file_stream_write;
    out->file_seek           = s5_file_stream_seek;
    out->file_close          = s5_file_stream_close;
    out->dir_list            = s5_dir_list;
    out->file_validate_83    = s5_file_validate_83;
    out->file_unlink         = s5_file_unlink;
    out->file_exists         = s5_file_exists;
    out->dir_exists          = s5_dir_exists;
    out->file_size64         = s5_file_size64;
    out->heap_alloc          = s5_heap_alloc;
    out->heap_free           = s5_heap_free;
    out->heap_get_stats      = s5_heap_get_stats;
    out->kv_flush            = s5_kv_flush;
    out->ui_invalidate       = s5_ui_invalidate;
    out->ui_toast            = s5_ui_toast;
    out->ui_is_open          = s5_ui_is_open;
    out->ui_open             = s5_ui_open;
    out->ui_close            = s5_ui_close;
    out->net_set_enabled     = s5_net_set_enabled;
    out->net_is_enabled      = s5_net_is_enabled;
    out->net_get_status      = s5_net_get_status;
    out->net_tcp_listen      = s5_net_tcp_listen;
    out->net_tcp_unlisten    = s5_net_tcp_unlisten;
    out->net_tcp_connect     = s5_net_tcp_connect;
    out->net_tcp_send        = s5_net_tcp_send;
    out->net_tcp_close       = s5_net_tcp_close;
    out->net_poll            = s5_net_poll;
    out->net_udp_open        = s5_net_udp_open;
    out->net_udp_sendto      = s5_net_udp_sendto;
    out->net_udp_close       = s5_net_udp_close;
    out->net_udp_get_port    = s5_net_udp_get_port;
    out->net_zc_tx_alloc     = s5_net_zc_tx_alloc;
    out->net_zc_tx_free      = s5_net_zc_tx_free;
    out->net_zc_tx_send_tcp  = s5_net_zc_tx_send_tcp;
    out->net_zc_tx_send_udp  = s5_net_zc_tx_send_udp;
    out->net_zc_rx_retain    = s5_net_zc_rx_retain;
    out->net_zc_rx_release   = s5_net_zc_rx_release;
    out->net_wifi_ctrl       = s5_net_wifi_ctrl;
    out->net_send_phys       = s5_net_send_phys;
    out->net_bench_set_enabled = s5_wifi_ui_set_bench_enabled;
    out->net_bench_is_enabled  = s5_wifi_ui_is_bench_enabled;
    out->net_c3_exec         = s5_net_c3_exec;
    out->net_c3_exec_abort   = s5_net_c3_exec_abort;
    out->bt_set_enabled      = s5_bt_set_enabled;
    out->bt_get_status       = s5_bt_get_status;
    out->bt_register_cb      = s5_bt_register_cb;
    out->bt_unregister_cb    = s5_bt_unregister_cb;
    out->bt_hci_send         = s5_bt_hci_send;
    out->bt_scan_start       = s5_bt_scan_start;
    out->bt_scan_stop        = s5_bt_scan_stop;
    out->bt_adv_start        = s5_bt_adv_start;
    out->bt_adv_stop         = s5_bt_adv_stop;
    out->bt_adv_raw          = s5_bt_adv_raw;
}

static void sshc_stop_listener(void) {
    /* Unlisten FIRST, then flip s_listening=0 and abort any active session under s_srv_lock
     * so no in-flight ACCEPT_EV or DATA command can race subsequent teardown/rebind. */
    int32_t lid = s_listener_id;
    s_listener_id = -1;
    if (lid >= 0)
        (void)s5_net_tcp_unlisten(lid);
    SshRuntimeSlab *rt = __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE);
    s5_mutex_lock(&s_srv_lock);
    s_listening = 0u;
    if (rt) {
        s5_ssh_hr_on_abort(&rt->api, &rt->srv);
        if (rt->srv.sess.active)
            ssh_abort_session(&rt->srv);
    }
    s5_mutex_unlock(&s_srv_lock);
}

static void sshc_reset_ring_counters(void) {
    s_trace_seq      = 0u;
    s_watch_seq      = 0u;
    s_ssh_bt_dev_cnt = 0u;
    s_ssh_bt_hci_seq = 0u;
}

static void sshc_free_runtime(void) {
    /* Atomically detach s_rt, s_srv_inited, and trace ring BEFORE waiting for SMP readers/workers */
    SshRuntimeSlab *rt = __atomic_exchange_n(&s_rt, (SshRuntimeSlab *)0, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_srv_inited, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_trace_ring_box, (SshTraceRingBox *)0, __ATOMIC_RELEASE);
    s5_dmb_sy();
    /* Wait for any SMP core mid-write inside ssh_trace_dispatch() or holding rt via sshc_rt_acquire() */
    for (uint32_t w = 0u;
         w < 50u && (__atomic_load_n(&s_trace_ring_users, __ATOMIC_ACQUIRE) != 0u ||
                     __atomic_load_n(&s_rt_users, __ATOMIC_ACQUIRE) != 0u);
         ++w)
        s5_yield_ms(2u);
    if (__atomic_load_n(&s_trace_ring_users, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&s_rt_users, __ATOMIC_ACQUIRE) == 0u) {
        s_ssh_patches_box = 0;
        s_cmd_out_box     = 0;
        s_watch_ring_box  = 0;
        s_ssh_bt_box      = 0;
        if (rt)
            s5_heap_free(rt);
    }
    sshc_reset_ring_counters();
}

static void sshc_teardown_active(int drop_net_ref) {
    /* 1. Stop listener & abort any active session FIRST under s_srv_lock so no SSH command
     *    (trace_add/read, mem_snap/diff, patch, udp_echo, bt_on) can run concurrently or after. */
    sshc_stop_listener();
    int had_hooks = 0;
    for (uint32_t i = 0u; i < SSH_TRACE_MAX_SLOTS; ++i)
        if (s_trace_slots[i].active) had_hooks = 1;
    /* 2. Detach trace ring pointer atomically BEFORE removing hooks; watch/BT/cmd boxes stay
     *    live until sshc_free_runtime() confirms s_rt_users == 0u. */
    __atomic_store_n(&s_trace_ring_box, (SshTraceRingBox *)0, __ATOMIC_RELEASE);
    s5_dmb_sy();
    SshRuntimeSlab *rt = __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE);
    if (rt) {
        s5_mutex_lock(&s_srv_lock);
        (void)cmd_undo_all_patches(&rt->api);
        s5_ssh_debug_cleanup(&rt->api);
        s5_mutex_unlock(&s_srv_lock);
        s5_ssh_bt_deinit(&rt->api);
    }
    if (had_hooks) s5_yield_ms(20u);
    sshc_free_runtime();
    if (drop_net_ref && s_net_held) {
        s_net_held = 0u;
        (void)s5_net_set_enabled(0);
    } else {
        s_net_held = 0u;
    }
}

static int sshc_ensure_runtime(void) {
    SshRuntimeSlab *rt = __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE);
    if (!rt) {
        rt = (SshRuntimeSlab *)s5_heap_alloc((uint32_t)sizeof(SshRuntimeSlab), 64u);
        if (!rt) return -1;
        ssh_memset(rt, 0u, (uint32_t)sizeof(SshRuntimeSlab));
        sshc_bind_core_api(&rt->api);
        s_ssh_patches_box = &rt->patches;
        s_cmd_out_box     = &rt->cmd_out;
        __atomic_store_n(&s_trace_ring_box, &rt->trace_ring, __ATOMIC_RELEASE);
        s_watch_ring_box  = &rt->watch_ring;
        s_ssh_bt_box      = &rt->bt_bufs;
        s5_dmb_sy();
        __atomic_store_n(&s_rt, rt, __ATOMIC_RELEASE);
    }
    if (!__atomic_load_n(&s_srv_inited, __ATOMIC_ACQUIRE)) {
        sshc_load_cfg_pass();
        SshBackend be = {
            rt, be_tcp_send, be_tcp_close,
            be_file_open, be_file_read, be_file_write, be_file_close,
            be_on_reboot, be_log_str, be_exec_ext,
            be_ext_on_data, be_ext_on_eof, be_ext_on_abort, be_yield_ms
        };
        s5_mutex_lock(&s_srv_lock);
        ssh_server_init(&rt->srv, &be, s_cfg_pass);
        s5_mutex_unlock(&s_srv_lock);
        s5_dmb_sy();
        __atomic_store_n(&s_srv_inited, 1u, __ATOMIC_RELEASE);
    }
    return 0;
}

/* ========================= s5_net CALLBACKS ============================== */

static void sshc_on_accept(void *ctx, int32_t lid, int32_t cid, uint32_t ip, uint16_t port) {
    (void)ctx; (void)lid; (void)ip; (void)port;
    SshRuntimeSlab *rt = sshc_rt_acquire();
    if (!rt) {
        (void)s5_net_tcp_close(cid);
        return;
    }
    int accepted = 0;
    s5_mutex_lock(&s_srv_lock);
    if (s_listening) {
        ssh_server_on_accept(&rt->srv, cid);
        accepted = 1;
    }
    s5_mutex_unlock(&s_srv_lock);
    sshc_rt_release();
    if (!accepted) {
        (void)s5_net_tcp_close(cid);
        return;
    }
    sshc_invalidate_if_open();
}

static void sshc_on_event(void *ctx, int32_t cid, uint32_t ev, const uint8_t *data, uint32_t len) {
    (void)ctx;
    int do_force_teardown = 0;
    int do_inval = 0;

    SshRuntimeSlab *rt = sshc_rt_acquire();
    if (ev == S5_NET_EV_DATA) {
        if (rt) {
            s5_mutex_lock(&s_srv_lock);
            ssh_server_on_data(&rt->srv, cid, data, len);
            s5_mutex_unlock(&s_srv_lock);
        }
    } else if (ev == S5_NET_EV_CLOSED) {
        if (rt) {
            s5_mutex_lock(&s_srv_lock);
            int was_sess = (rt->srv.sess.active && rt->srv.sess.conn_id == cid) ? 1 : 0;
            ssh_server_on_close(&rt->srv, cid);
            s5_mutex_unlock(&s_srv_lock);
            if (!was_sess && cid == s_listener_id)
                s_listener_id = -1;
        } else if (cid == s_listener_id) {
            s_listener_id = -1;
        }
        if (!s5_net_is_enabled())
            do_force_teardown = 1;
        do_inval = 1;
    } else if (ev == S5_NET_EV_TICK) {
        if (rt) {
            s5_mutex_lock(&s_srv_lock);
            s5_ssh_watch_tick();
            ssh_server_tick(&rt->srv);
            s5_mutex_unlock(&s_srv_lock);
        }
    }
    if (rt) sshc_rt_release();

    if (do_force_teardown) {
        /* Trylock s_ctrl_lock (never block) to avoid AB-BA deadlock with s_net.ctrl_lock;
         * if busy, the holder or the 500 ms tick will complete teardown cleanly. */
        if (s5_mutex_trylock_bounded(&s_ctrl_lock, 0u)) {
            if (!s5_net_is_enabled()) {
                sshc_teardown_active(0);
                s_ssh_enable = 0;
            }
            s5_mutex_unlock(&s_ctrl_lock);
        }
    }
    if (do_inval)
        sshc_invalidate_if_open();
}

static int32_t sshc_start_listener(void) {
    s5_mutex_lock(&s_srv_lock);
    s_listening = 1u;
    s5_mutex_unlock(&s_srv_lock);
    int32_t lid = s5_net_tcp_listen((uint16_t)s_ssh_port, sshc_on_accept, sshc_on_event, 0);
    if (lid < 0) {
        s5_mutex_lock(&s_srv_lock);
        s_listening = 0u;
        s5_mutex_unlock(&s_srv_lock);
    }
    s_listener_id = lid;
    return lid;
}

/* ========================= ENABLE / DISABLE ============================== */

static int sshc_apply_state(void) {
    if (!s_ssh_enable) {
        s_retry_left = 0u;
        sshc_teardown_active(1);
        return S5_NET_OK;
    }

    if (sshc_ensure_runtime() != 0)
        return -1;
    if (!s_net_held) {
        int nrc = s5_net_set_enabled(1);
        if (nrc != S5_NET_OK) {
            sshc_free_runtime();
            return nrc;
        }
        s_net_held   = 1u;
        s_retry_left = 0u;
    }
    s5_ssh_bt_init(&s_rt->api);
    if (s_listener_id < 0) {
        int32_t lid = sshc_start_listener();
        if (lid < 0) {
            sshc_teardown_active(1);
            return lid;
        }
    }
    return S5_NET_OK;
}

static void sshc_save_kv(void) {
    if (s_ssh_kv == S5_KV_INVALID_HANDLE)
        s_ssh_kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    if (s_ssh_kv != S5_KV_INVALID_HANDLE) {
        (void)s5_kv_set_i32(s_ssh_kv, S5_SSH_KV_EN, s_ssh_enable);
        (void)s5_kv_set_i32(s_ssh_kv, S5_SSH_KV_PORT, s_ssh_port);
        s5_ui_mark_cfg_dirty();
    }
}

/* ========================= PUBLIC CORE API =============================== */

int s5_ssh_core_set_enabled(int enable) {
    int want = enable ? 1 : 0;
    s5_mutex_lock(&s_ctrl_lock);
    if (want == s_ssh_enable && (!want || (s_net_held && s_listener_id >= 0))) {
        s5_mutex_unlock(&s_ctrl_lock);
        return S5_NET_OK;
    }
    s_ssh_enable = want;
    int rc = sshc_apply_state();
    if (want && rc != S5_NET_OK) {
        if (!s_net_held) s_ssh_enable = 0;
        s5_mutex_unlock(&s_ctrl_lock);
        return rc;
    }
    sshc_save_kv();
    s5_mutex_unlock(&s_ctrl_lock);
    return S5_NET_OK;
}

int s5_ssh_core_is_enabled(void) {
    return (s_ssh_enable && s_net_held) ? 1 : 0;
}

int s5_ssh_core_set_port(int32_t port) {
    if (port < 22 || port > 9999) return S5_ERR_INVAL;
    s5_mutex_lock(&s_ctrl_lock);
    if (port == s_ssh_port) {
        s5_mutex_unlock(&s_ctrl_lock);
        return S5_OK;
    }
    s_ssh_port = port;
    sshc_save_kv();
    if (s_ssh_enable && s_net_held) {
        sshc_stop_listener();
        int32_t lid = sshc_start_listener();
        if (lid < 0) {
            S5_LOG("[ssh] tcp_listen rebind failed\n");
            s5_mutex_unlock(&s_ctrl_lock);
            return lid;
        }
    }
    s5_mutex_unlock(&s_ctrl_lock);
    return S5_OK;
}

int32_t s5_ssh_core_get_port(void) {
    return s_ssh_port;
}

void s5_ssh_core_on_poll_tick(uint32_t elapsed_ms) {
    if (!s_ssh_enable && !s_net_held &&
        !__atomic_load_n(&s_rt, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_reboot_requested, __ATOMIC_ACQUIRE))
        return;

    /* Execute deferred SSH cold reboot strictly OUTSIDE s5_net_poll() (poll_busy == 0)
     * so s5_net_release_owner() drains plugin DMA cleanly with zero self-stall! */
    if (__atomic_exchange_n(&s_reboot_requested, 0u, __ATOMIC_ACQ_REL) != 0u) {
        S5_LOG("[ssh] executing safe cold reboot\n");
        s5_yield_ms(200u);
        sshc_cold_reboot();
        return;
    }

    /* Run deferred plugin_unload/hot_load/hot_run strictly OUTSIDE s5_net_poll() (poll_busy == 0),
     * serialized across SMP cores (uiTSK + key-poll task) with unified s_rt_users refcount guard. */
    if (__sync_lock_test_and_set(&s_hr_poll_busy, 1u) == 0u) {
        SshRuntimeSlab *rt = sshc_rt_acquire();
        if (rt && __atomic_load_n(&s_srv_inited, __ATOMIC_ACQUIRE))
            s5_ssh_hr_poll_deferred(&rt->api, &rt->srv);
        if (rt) sshc_rt_release();
        __sync_lock_release(&s_hr_poll_busy);
    }

    if (!s5_mutex_trylock_bounded(&s_ctrl_lock, 0u))
        return;
    s_sync_acc_ms += elapsed_ms;
    if (s_sync_acc_ms < 500u) {
        s5_mutex_unlock(&s_ctrl_lock);
        return;
    }
    s_sync_acc_ms = 0u;

    int do_inval = 0;
    if (s_ssh_enable && !s_net_held) {
        if (s_retry_left > 0u) {
            s_retry_left--;
            int rc = sshc_apply_state();
            if (rc == S5_NET_ERR_NO_DAEMON) {
                s_retry_left = 0u;
                s_ssh_enable = 0;
                do_inval = 1;
            } else if (rc == S5_NET_OK) {
                s_retry_left = 0u;
                do_inval = 1;
            } else if (s_retry_left == 0u) {
                s_ssh_enable = 0;
                do_inval = 1;
            }
        }
    } else if (s_net_held && !s5_net_is_enabled()) {
        sshc_teardown_active(0);
        s_ssh_enable = 0;
        do_inval = 1;
    } else if (s_ssh_enable && s_net_held && s_listener_id < 0 && __atomic_load_n(&s_rt, __ATOMIC_ACQUIRE)) {
        (void)sshc_start_listener();
    }
    s5_mutex_unlock(&s_ctrl_lock);
    if (do_inval)
        sshc_invalidate_if_open();
}

void s5_ssh_core_shutdown(void) {
    s5_mutex_lock(&s_ctrl_lock);
    s_retry_left  = 0u;
    s_sync_acc_ms = 0u;
    __atomic_store_n(&s_reboot_requested, 0u, __ATOMIC_RELEASE);
    sshc_teardown_active(1);
    s_ssh_enable = 0;
    s_ssh_kv     = S5_KV_INVALID_HANDLE;
    volatile char *zp = (volatile char *)s_cfg_pass;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(s_cfg_pass); ++i) zp[i] = '\0';
    s5_mutex_unlock(&s_ctrl_lock);
}

void s5_ssh_core_shutdown_poweroff(void) {
    /* Pure-RAM dram_sleep path: detach trace ring pointer atomically BEFORE removing hooks;
     * zero heap_free, zero blocking ICC/SD I/O. */
    SshRuntimeSlab *rt = __atomic_exchange_n(&s_rt, (SshRuntimeSlab *)0, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_srv_inited, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_trace_ring_box, (SshTraceRingBox *)0, __ATOMIC_RELEASE);
    s_watch_ring_box      = 0;
    s_ssh_bt_box          = 0;
    s5_dmb_sy();
    if (rt) {
        (void)cmd_undo_all_patches(&rt->api);
        s5_ssh_debug_cleanup_ex(&rt->api, 1);
    }
    s5_ssh_hr_poweroff_reset();
    __atomic_store_n(&s_reboot_requested, 0u, __ATOMIC_RELEASE);
    volatile char *zp = (volatile char *)s_cfg_pass;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(s_cfg_pass); ++i) zp[i] = '\0';
    s_ssh_patches_box     = 0;
    s_cmd_out_box         = 0;
    s_listener_id         = -1;
    s_listening           = 0u;
    s_net_held            = 0u;
    s_ssh_enable          = 0;
    s_retry_left          = 0u;
    s_sync_acc_ms         = 0u;
    s_ssh_kv              = S5_KV_INVALID_HANDLE;
    s_ssh_bt_hdl          = -1;
    s_ssh_bt_scan_started = 0u;
    s_ssh_bt_adv_started  = 0u;
    s_ssh_bt_power_held   = 0u;
    sshc_reset_ring_counters();
}

/* ========================= NETWORK PANEL UI CALLBACKS ==================== */

static int32_t ui_get_ssh_en(void *ctx) { (void)ctx; return s_ssh_enable; }

static void ui_set_ssh_en(void *ctx, int32_t v) {
    (void)ctx;
    int want = v ? 1 : 0;
    int rc = s5_ssh_core_set_enabled(want);
    if (!want) {
        s5_ui_toast(s5_net_is_enabled() ? "CORE.ssh.toast_off_held" : "CORE.ssh.toast_off", 1500u);
    } else if (rc == S5_NET_OK) {
        s5_ui_toast("CORE.ssh.toast_on", 1800u);
    } else if (rc == S5_NET_ERR_NO_DAEMON) {
        s5_ui_toast("CORE.net.need_base", 2500u);
    } else if (rc == S5_NET_ERR_BUSY) {
        s5_ui_toast("CORE.net.busy", 2000u);
    } else {
        s5_ui_toast("CORE.ssh.toast_fail", 2000u);
    }
    sshc_invalidate_if_open();
}

static int32_t ui_get_ssh_port(void *ctx) { (void)ctx; return s_ssh_port; }

static void ui_set_ssh_port(void *ctx, int32_t v) {
    (void)ctx;
    (void)s5_ssh_core_set_port(v);
    sshc_invalidate_if_open();
}

static void ui_fmt_ssh_addr(void *ctx, char *out, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    out[0] = '\0';
    if (!s_ssh_enable || !s_net_held) {
        sshc_append_str(out, &p, cap, s5_ui_tr("CORE.net.st_off"));
        return;
    }
    S5NetStatus st;
    int st_rc = s5_net_get_status(&st);
    if (st_rc == S5_NET_ERR_NO_DAEMON) {
        sshc_append_str(out, &p, cap, s5_ui_tr("CORE.net.need_base"));
        return;
    }
    if (!st.linux_ready) {
        sshc_append_str(out, &p, cap, s5_ui_tr("CORE.net.st_wait_cpu3"));
        return;
    }
    if (!st.wifi_up || st.ipv4_be == 0u) {
        sshc_append_str(out, &p, cap, s5_ui_tr("CORE.ssh.wait_wifi"));
        return;
    }
    sshc_append_ipv4(out, &p, cap, st.ipv4_be);
    sshc_append_str(out, &p, cap, ":");
    sshc_append_u32(out, &p, cap, (uint32_t)s_ssh_port);
    if (s_listener_id < 0)
        sshc_append_str(out, &p, cap, s5_ui_tr("CORE.ssh.idle"));
}

static void ui_fmt_ssh_stats(void *ctx, char *out, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    out[0] = '\0';
    SshRuntimeSlab *rt = sshc_rt_acquire();
    if (!s_ssh_enable || !rt) {
        if (rt) sshc_rt_release();
        sshc_append_str(out, &p, cap, s5_ui_tr("CORE.net.st_off"));
        return;
    }
    uint32_t sess = rt->srv.total_sessions;
    uint32_t cmds = rt->srv.cmd_count;
    sshc_rt_release();
    sshc_append_str(out, &p, cap, s5_ui_tr(s_custom_pass ? "CORE.ssh.pass_custom" : "CORE.ssh.pass_def"));
    sshc_append_str(out, &p, cap, s5_ui_tr("CORE.ssh.sess"));
    sshc_append_u32(out, &p, cap, sess);
    sshc_append_str(out, &p, cap, s5_ui_tr("CORE.ssh.cmd"));
    sshc_append_u32(out, &p, cap, cmds);
}

static void ui_reboot_dlg_cb(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (btn_idx == 1)
        sshc_cold_reboot();
}

static void ui_action_reboot(void *ctx) {
    (void)ctx;
    S5UiDialogSpec dlg = {
        .title       = "CORE.ssh.dlg_reb_title",
        .message     = "CORE.ssh.dlg_reb_msg",
        .btn_left    = "CORE.cancel",
        .btn_right   = "CORE.ssh.dlg_reb_ok",
        .default_btn = 0u,
        .ctx         = 0,
        .on_result   = ui_reboot_dlg_cb,
    };
    (void)s5_ui_show_dialog(&dlg);
}

void s5_ssh_core_register_ui(S5UiHandle l1_net) {
    s5_mutex_init(&s_ctrl_lock);
    s5_mutex_init(&s_srv_lock);
    __atomic_store_n(&s_rt_users, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_reboot_requested, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_rt, (SshRuntimeSlab *)0, __ATOMIC_RELEASE);
    s_ssh_kv              = S5_KV_INVALID_HANDLE;
    s_ssh_enable          = 0; /* Default OFF -> strict zero overhead! */
    s_ssh_port            = S5_SSH_DEFAULT_PORT;
    s_listener_id         = -1;
    s_listening           = 0u;
    s_net_held            = 0u;
    __atomic_store_n(&s_srv_inited, 0u, __ATOMIC_RELEASE);
    s_custom_pass         = 0u;
    s_retry_left          = 0u;
    s_sync_acc_ms         = 0u;
    s_ssh_bt_hdl          = -1;
    s_ssh_bt_scan_started = 0u;
    s_ssh_bt_adv_started  = 0u;
    s_ssh_bt_power_held   = 0u;
    sshc_reset_ring_counters();

    /* Load persisted settings from Core "_sys" KV (default OFF if absent) */
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    if (kv != S5_KV_INVALID_HANDLE) {
        s_ssh_kv = kv;
        int32_t v = 0;
        if (s5_kv_get_i32(kv, S5_SSH_KV_EN, &v) == S5_KV_OK)
            s_ssh_enable = v ? 1 : 0;
        if (s5_kv_get_i32(kv, S5_SSH_KV_PORT, &v) == S5_KV_OK && v >= 22 && v <= 9999)
            s_ssh_port = v;
    }

    if (l1_net >= 0) {
        S5UiHandle l2_ssh = s5_ui_add_l2_tab(l1_net, "CORE.ssh.tab");
        if (l2_ssh >= 0) {
            S5UiItemSpec it;
            ssh_memset(&it, 0u, (uint32_t)sizeof(it));
            it.plugin_fourcc = S5_SSH_FOURCC;
            it.item_id = 0x401u; it.kind = S5_UI_TOGGLE; it.flags = S5_UI_FLAG_HIGHLIGHT_ON;
            it.label = "CORE.ssh.en"; it.get_val = ui_get_ssh_en; it.set_val = ui_set_ssh_en;
            (void)s5_ui_register_item(l2_ssh, &it);

            ssh_memset(&it, 0u, (uint32_t)sizeof(it));
            it.plugin_fourcc = S5_SSH_FOURCC;
            it.item_id = 0x402u; it.kind = S5_UI_INT; it.flags = S5_UI_FLAG_NONE;
            it.label = "CORE.ssh.port";
            it.int_min = 22; it.int_max = 9999; it.int_step = 1; it.int_fast_step = 100;
            it.get_val = ui_get_ssh_port; it.set_val = ui_set_ssh_port;
            (void)s5_ui_register_item(l2_ssh, &it);

            ssh_memset(&it, 0u, (uint32_t)sizeof(it));
            it.plugin_fourcc = S5_SSH_FOURCC;
            it.item_id = 0x403u; it.kind = S5_UI_INFO; it.flags = S5_UI_FLAG_LIVE;
            it.label = "CORE.ssh.addr"; it.refresh_ms = 500u; it.format_val = ui_fmt_ssh_addr;
            (void)s5_ui_register_item(l2_ssh, &it);

            ssh_memset(&it, 0u, (uint32_t)sizeof(it));
            it.plugin_fourcc = S5_SSH_FOURCC;
            it.item_id = 0x404u; it.kind = S5_UI_INFO; it.flags = S5_UI_FLAG_LIVE;
            it.label = "CORE.ssh.stats"; it.refresh_ms = 500u; it.format_val = ui_fmt_ssh_stats;
            (void)s5_ui_register_item(l2_ssh, &it);

            ssh_memset(&it, 0u, (uint32_t)sizeof(it));
            it.plugin_fourcc = S5_SSH_FOURCC;
            it.item_id = 0x405u; it.kind = S5_UI_ACTION; it.flags = S5_UI_FLAG_NONE;
            it.label = "CORE.ssh.reboot"; it.on_action = ui_action_reboot;
            (void)s5_ui_register_item(l2_ssh, &it);
        }
    }

    /* Strictly zero overhead on boot when s_ssh_enable == 0 (default!).
     * Even if persisted ON in KV, defer enable to the first heartbeat tick so
     * s5_ui_finalize_boot() never blocks on SD (SSH.CFG) or ICC kicks. */
    if (s_ssh_enable) {
        s_retry_left  = 6u;
        s_sync_acc_ms = 500u;
    }
    S5_LOG("[ssh] core ready\n");
}
