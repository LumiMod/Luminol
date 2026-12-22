/* Luminol DevLink — Zero-SD-Swap USB-C PTP (04DA:2382) Live Loader & Debugger
 *
 * Intercepts 09_postboot5.bin @ 0x07F6943E (bl 0x07F81578) with a single 4-byte
 * BL hook. Non-DevLink PTP opcodes are forwarded untouched to stock 0x07F81578.
 *
 * Safety invariants:
 *   - SoftFP-ABI, Zero ARM BLX, max_stack <= 1024 B
 *   - MEM_READ strictly whitelisted to safe mapped DRAM (rejects MMIO / unmapped)
 *   - FILE_WRITE blocks firmware updater filenames (MC801e.upd / *.upd)
 *   - PUSH_PLUGIN validates S5P3 header + CRC32 BEFORE unloading any live plugin
 */
#include "s5_devlink.h"
#include "s5_key_abi.h"
#include "s5_sdk.h"
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"

typedef void     (*ptp_msg_fn)(S5PtpMsg *msg);
typedef uint32_t (*usb_get_work_buf_fn)(void);
typedef void    *(*usb_map_uncached_fn)(uint32_t addr, uint32_t flag);
typedef void     (*usb_dcache_clean_fn)(void);
typedef void     (*ptp_send_resp_fn)(void *usb_buf);
typedef void     (*rtos_post_msg_fn)(uint32_t q1, void *ctx, uint32_t q2, uint32_t q3,
                                     uint32_t msg_id, uint32_t type4, void *param);

typedef enum {
    DL_PHASE_IDLE      = 0u,
    DL_PHASE_DATA_IN   = 1u,
    DL_PHASE_DATA_OUT  = 2u,
    DL_PHASE_RESP_WAIT = 3u,
} DlPhase;

static S5HookId   s_hk_ptp       = S5_HOOK_INVALID_ID;
static ptp_msg_fn s_next_ptp_msg = 0;
static uint32_t   s_ptp_heals    = 0u;
static S5TryLock  s_poll_heal_lock = S5_TRYLOCK_INIT;
static const S5DevLinkTransport *s_custom_tr = 0;

/* Active transaction state (single-threaded inside USB PTP task) */
static uint16_t   s_active_op    = 0u;
static uint8_t    s_phase        = DL_PHASE_IDLE;
static uint8_t    s_rx_overflow  = 0u;
static uint32_t   s_rx_off       = 0u;
static uint32_t   s_rx_expected  = 0u;
static uint32_t   s_rx_chunks    = 0u;
static S5PtpHdr   s_cmd_snap;
static char       s_staged_path[64];
static uint32_t    s_wr_fd       = 0u;
static uint8_t     s_wr_open     = 0u;
static S5TaskMutex s_wr_lock     = S5_TASK_MUTEX_INIT;

static uint16_t   s_pending_rc     = S5_PTP_RC_OK;
static uint32_t   s_pending_npar   = 0u;
static uint32_t   s_pending_par[5];

/* ========================== Transport Abstraction ========================== */

static S5PtpHdr *tr_cmd_hdr(void) {
    if (s_custom_tr && s_custom_tr->cmd_hdr) return s_custom_tr->cmd_hdr;
    return (S5PtpHdr *)(uintptr_t)S5_VA_PTP_CMD_HDR;
}

static S5PtpHdr *tr_resp_hdr(void) {
    if (s_custom_tr && s_custom_tr->resp_hdr) return s_custom_tr->resp_hdr;
    return (S5PtpHdr *)(uintptr_t)S5_VA_PTP_RESP_HDR;
}

static uint8_t *tr_stage_buf(uint32_t *out_cap) {
    if (s_custom_tr && s_custom_tr->stage_buf && s_custom_tr->stage_cap > 0u) {
        if (out_cap) *out_cap = s_custom_tr->stage_cap;
        return s_custom_tr->stage_buf;
    }
    if (out_cap) *out_cap = S5_DEVLINK_STAGE_SIZE;
    return (uint8_t *)(uintptr_t)S5_DEVLINK_STAGE_ADDR;
}

static void *tr_get_tx_buf(void) {
    if (s_custom_tr && s_custom_tr->get_tx_buf) return s_custom_tr->get_tx_buf();
#ifdef S5_HOST_TEST
    return 0;
#else
    usb_get_work_buf_fn get_wb = (usb_get_work_buf_fn)(uintptr_t)(S5_VA_USB_GET_WORK_BUF | 1u);
    usb_map_uncached_fn map_uc = (usb_map_uncached_fn)(uintptr_t)(S5_VA_USB_MAP_UNCACHED | 1u);
    uint32_t base = get_wb();
    if (base == 0u) return 0;
    return map_uc(base + 0x7F800u, 0u);
#endif
}

static void tr_send_data_in(void *usb_buf, uint32_t total_len) {
    if (s_custom_tr && s_custom_tr->send_data_in) {
        s_custom_tr->send_data_in(usb_buf, total_len);
        return;
    }
#ifndef S5_HOST_TEST
    volatile S5PtpXferReq *req = (volatile S5PtpXferReq *)(uintptr_t)S5_VA_PTP_TX_REQ;
    req->is_last = 1u;
    req->pad[0]  = 0u;
    req->pad[1]  = 0u;
    req->pad[2]  = 0u;
    req->buf_va  = (uint32_t)(uintptr_t)usb_buf;
    req->len     = total_len;
    s5_dcache_clean((uint32_t)(uintptr_t)usb_buf, total_len);
    ((usb_dcache_clean_fn)(uintptr_t)(S5_VA_USB_DCACHE_CLEAN | 1u))();
    ((rtos_post_msg_fn)(uintptr_t)(S5_VA_RTOS_POST_MSG | 1u))(
        0x97u, (void *)(uintptr_t)S5_VA_PTP_TX_CTX, 0x97u, 0x9Cu,
        S5_PTP_MSG_TX_DATA_IN, 4u, (void *)(uintptr_t)S5_VA_PTP_TX_REQ);
#else
    (void)usb_buf; (void)total_len;
#endif
}

static void tr_send_resp(void *usb_buf) {
    if (s_custom_tr && s_custom_tr->send_resp) {
        s_custom_tr->send_resp(usb_buf);
        return;
    }
#ifndef S5_HOST_TEST
    ((ptp_send_resp_fn)(uintptr_t)(S5_VA_PTP_SEND_RESP | 1u))(usb_buf);
#else
    (void)usb_buf;
#endif
}

static void tr_arm_data_out(void) {
    if (s_custom_tr && s_custom_tr->arm_data_out) {
        s_custom_tr->arm_data_out();
        return;
    }
#ifndef S5_HOST_TEST
    ((rtos_post_msg_fn)(uintptr_t)(S5_VA_RTOS_POST_MSG | 1u))(
        0x97u, (void *)(uintptr_t)S5_VA_PTP_RX_CTX, 0x97u, 0x9Cu,
        S5_PTP_MSG_ARM_DATA_OUT, 4u, 0);
#endif
}

static void tr_fwd_stock(S5PtpMsg *msg) {
    if (s_custom_tr && s_custom_tr->fwd_stock) {
        s_custom_tr->fwd_stock(msg);
        return;
    }
    if (s_next_ptp_msg)
        s_next_ptp_msg(msg);
}

/* ========================== Helpers & Safety Gates ========================= */

static void dl_write_resp_hdr(uint16_t rc, const uint32_t *params, uint32_t nparams) {
    S5PtpHdr *resp = tr_resp_hdr();
    if (nparams > 5u) nparams = 5u;
    resp->length   = 12u + nparams * 4u;
    resp->type     = 3u;
    resp->opcode   = rc;
    resp->trans_id = s_cmd_snap.trans_id;
    for (uint32_t i = 0u; i < nparams; ++i)
        resp->param[i] = params[i];
}

static void dl_reply_now(uint16_t rc, const uint32_t *params, uint32_t nparams) {
    void *tx = tr_get_tx_buf();
    dl_write_resp_hdr(rc, params, nparams);
    s_phase = DL_PHASE_RESP_WAIT;
    if (tx) tr_send_resp(tx);
}

static void dl_begin_data_in(const void *payload, uint32_t payload_len,
                             uint16_t resp_rc, const uint32_t *resp_params, uint32_t resp_nparams) {
    void *tx = tr_get_tx_buf();
    if (!tx || payload_len > S5_DEVLINK_MAX_TX_CHUNK) {
        dl_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }
    uint8_t *dst = (uint8_t *)tx;
    uint32_t total = 12u + payload_len;
    uint16_t type = 2u;
    uint16_t op   = s_cmd_snap.opcode;
    uint32_t tid  = s_cmd_snap.trans_id;
    __builtin_memcpy(dst + 0u, &total, 4u);
    __builtin_memcpy(dst + 4u, &type,  2u);
    __builtin_memcpy(dst + 6u, &op,    2u);
    __builtin_memcpy(dst + 8u, &tid,   4u);
    if (payload && payload_len > 0u)
        __builtin_memcpy(dst + 12u, payload, payload_len);

    s_pending_rc   = resp_rc;
    s_pending_npar = (resp_nparams > 5u) ? 5u : resp_nparams;
    for (uint32_t i = 0u; i < s_pending_npar; ++i)
        s_pending_par[i] = resp_params[i];

    s_phase = DL_PHASE_DATA_IN;
    tr_send_data_in(tx, total);
}

static int dl_is_safe_dram_range(uint32_t addr, uint32_t len) {
    if (len == 0u || len > S5_DEVLINK_MAX_TX_CHUNK) return 0;
    if (addr + len < addr) return 0; /* wrap-around guard */
    uint32_t end = addr + len;
    /* Safe mapped DRAM low-VA (0x06280000..0x0FFFFFFF) or high-VA (0x86280000..0x8FFFFFFF).
     * Strictly excludes MMIO (0x70000000..0x7FFFFFFF), vectors, and unmapped regions! */
    if (addr >= 0x06280000u && end <= 0x10000000u) return 1;
    if (addr >= 0x86280000u && end <= 0x90000000u) return 1;
    return 0;
}

static char dl_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static int dl_ends_with_ci(const char *s, const char *suffix) {
    uint32_t sl = 0u, fl = 0u;
    while (s[sl]) sl++;
    while (suffix[fl]) fl++;
    if (fl > sl) return 0;
    for (uint32_t i = 0u; i < fl; ++i) {
        if (dl_upper(s[sl - fl + i]) != dl_upper(suffix[i]))
            return 0;
    }
    return 1;
}

/* Strict path validator for FILE_WRITE / FILE_READ:
 * Requires A:\... or B:\..., blocks ".." traversal, blocks .UPD firmware files! */
static int dl_validate_sd_path(const char *path, int for_write) {
    if (!path) return 0;
    char d = dl_upper(path[0]);
    if ((d != 'A' && d != 'B') || path[1] != ':' || path[2] != '\\' || path[3] == '\0')
        return 0;
    uint32_t n = 0u;
    while (n < 63u && path[n]) {
        /* Reject spaces (0x20), slashes, control chars, and non-ASCII so FAT32 trailing-space
         * normalization can never bypass the .UPD red-line check. */
        if (path[n] == '/' || (uint8_t)path[n] <= 0x20u || (uint8_t)path[n] > 0x7Eu)
            return 0;
        if (path[n] == '.' && path[n + 1u] == '.')
            return 0;
        n++;
    }
    if (path[n] != '\0') return 0;
    if (n > 0u && (path[n - 1u] == '.' || path[n - 1u] == '\\')) return 0;
    if (s5_file_validate_83(path) != S5_OK)
        return 0;
    if (for_write && dl_ends_with_ci(path, ".UPD"))
        return 0; /* Hardware red line: never allow creating MC801e.upd! */
    return 1;
}

static void dl_copy_zstr(char *dst, uint32_t cap, const uint8_t *src, uint32_t src_len) {
    uint32_t lim = (src_len < cap - 1u) ? src_len : (cap - 1u);
    uint32_t i = 0u;
    while (i < lim && src[i] != 0u) {
        dst[i] = (char)src[i];
        i++;
    }
    dst[i] = '\0';
}

/* ========================== Command Implementations ======================== */

static void dl_exec_ping(void) {
    S5DevLinkInfo info;
    uint32_t stage_cap = 0u;
    (void)tr_stage_buf(&stage_cap);

    uint32_t log_seq = 0u;
    if (S5_LOG_ENABLED()) {
        char tmp_ch = 0;
        (void)s5_log_read_linear(&tmp_ch, 1u, &log_seq);
    }

    info.magic            = S5_DEVLINK_MAGIC;
    info.version          = S5_DEVLINK_VERSION;
    info.core_abi         = S5_DK_ABI_MAJOR;
    info.plugin_abi       = S5_PLUGIN_ABI_MAJOR;
    info.plugins_loaded   = (uint32_t)g_plugin_ledger.loaded_count;
    info.plugins_listed   = (uint32_t)g_plugin_ledger.listed_count;
    info.hooks_active     = s5_hook_active_count();
    info.arena_used_bytes = g_plugin_ledger.arena_used_bytes;
    info.arena_free_bytes = s5_plugin_arena_free_bytes();
    info.stage_cap_bytes  = stage_cap;
    info.ui_visible       = (uint32_t)s5_ui_is_open();
    info.ptp_hook_heals   = s_ptp_heals;
    info.ring_log_seq     = log_seq;
    info.fb0_addr         = S5_VA_OSD_FB0;
    info.fb_width         = S5_OSD_FB_WIDTH;
    info.fb_height        = S5_OSD_FB_HEIGHT;

    dl_begin_data_in(&info, (uint32_t)sizeof(info), S5_PTP_RC_OK, 0, 0u);
}

static void dl_exec_ledger(void) {
    dl_begin_data_in(&g_plugin_ledger, (uint32_t)sizeof(g_plugin_ledger), S5_PTP_RC_OK, 0, 0u);
}

static void dl_exec_log_read(uint32_t src_id) {
    if (!S5_LOG_ENABLED()) {
        dl_reply_now(S5_PTP_RC_ACCESS_DENIED, 0, 0u);
        return;
    }

    uint32_t cap = 0u;
    uint8_t *buf = tr_stage_buf(&cap);
    if (!buf || cap < 4096u) {
        dl_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }

    if (src_id == 0u) {
        uint32_t seq = 0u;
        uint32_t n = s5_log_read_linear((char *)buf, 4096u, &seq);
        uint32_t pars[2] = { n, seq };
        dl_begin_data_in(buf, n, S5_PTP_RC_OK, pars, 2u);
        return;
    }

    /* Unified SD log file: src_id 1 (and legacy alias 2) read A:\S5_DK.LOG (fallback B:\S5_DK.LOG) */
    if (src_id != 1u && src_id != 2u) {
        dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
        return;
    }
    char log_path[24];
    log_path[0] = (s5_log_get_boot_drive() != 0u) ? 'B' : 'A';
    log_path[1] = ':';
    log_path[2] = '\\';
    dl_copy_zstr(log_path + 3u, (uint32_t)sizeof(log_path) - 3u,
                 (const uint8_t *)"S5_DK.LOG", 16u);
    uint32_t read_len = 0u;
    uint32_t max_r = (cap > 65536u) ? 65536u : cap;
    if (s5_file_read_all(log_path, buf, max_r, &read_len) != S5_OK) {
        /* Fallback to the alternate SD slot if booted from B:\ or A:\ mismatch */
        log_path[0] = (log_path[0] == 'B') ? 'A' : 'B';
        if (s5_file_read_all(log_path, buf, max_r, &read_len) != S5_OK) {
            dl_reply_now(S5_PTP_RC_OBJ_NOT_FOUND, 0, 0u);
            return;
        }
    }
    uint32_t pars[1] = { read_len };
    dl_begin_data_in(buf, read_len, S5_PTP_RC_OK, pars, 1u);
}

static void dl_exec_mem_read(uint32_t addr, uint32_t len) {
    if (!dl_is_safe_dram_range(addr, len)) {
        dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
        return;
    }
    uint32_t pars[2] = { addr, len };
    dl_begin_data_in((const void *)(uintptr_t)addr, len, S5_PTP_RC_OK, pars, 2u);
}

static void dl_exec_screen_grab(uint32_t byte_off, uint32_t len, uint32_t fb_idx) {
    uint32_t fb_base = (fb_idx == 1u) ? S5_VA_OSD_FB1 : S5_VA_OSD_FB0;
    if (byte_off >= S5_OSD_FB_BYTES || len == 0u) {
        dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
        return;
    }
    uint32_t rem = S5_OSD_FB_BYTES - byte_off;
    uint32_t n = (len < rem) ? len : rem;
    if (n > S5_DEVLINK_MAX_TX_CHUNK) n = S5_DEVLINK_MAX_TX_CHUNK;
    uint32_t pars[2] = { byte_off, n };
    dl_begin_data_in((const void *)(uintptr_t)(fb_base + byte_off), n, S5_PTP_RC_OK, pars, 2u);
}

static void dl_close_wr_stream_ex(int bounded) {
    int got = bounded ? s5_mutex_trylock_bounded(&s_wr_lock, 256u) : (s5_mutex_lock(&s_wr_lock), 1);
    if (!got) return;
    if (s_wr_open) {
        uint32_t fd = s_wr_fd;
        s_wr_open = 0u;
        s_wr_fd   = 0u;
        s5_file_stream_close(fd);
    }
    s5_mutex_unlock(&s_wr_lock);
}

static void dl_close_wr_stream(void) {
    dl_close_wr_stream_ex(0);
}

static void dl_exec_file_read(uint32_t off, uint32_t req_len) {
    if (!dl_validate_sd_path(s_staged_path, 0)) {
        dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
        return;
    }
    uint32_t cap = 0u;
    uint8_t *buf = tr_stage_buf(&cap);
    if (!buf || cap == 0u) {
        dl_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }
    uint32_t n = (req_len == 0u || req_len > cap) ? cap : req_len;
    if (n > S5_DEVLINK_MAX_TX_CHUNK) n = S5_DEVLINK_MAX_TX_CHUNK;
    uint32_t got = 0u;
    uint32_t eof = 0u;
    if (s5_file_read_chunk(s_staged_path, off, buf, n, &got, &eof) != S5_OK) {
        dl_reply_now(S5_PTP_RC_OBJ_NOT_FOUND, 0, 0u);
        return;
    }
    uint32_t pars[2] = { got, eof };
    dl_begin_data_in(buf, got, S5_PTP_RC_OK, pars, 2u);
}

static void dl_finish_data_out(void) {
    if (s_rx_overflow) {
        if (s_active_op == S5_PTP_OP_FILE_WRITE)
            dl_close_wr_stream();
        dl_reply_now(S5_PTP_RC_STORE_FULL, 0, 0u);
        return;
    }
    uint32_t cap = 0u;
    uint8_t *buf = tr_stage_buf(&cap);
    if (!buf) {
        if (s_active_op == S5_PTP_OP_FILE_WRITE)
            dl_close_wr_stream();
        dl_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
        return;
    }

    if (s_active_op == S5_PTP_OP_PUSH_PLUGIN) {
        if (s_rx_off <= 32u) {
            dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
            return;
        }
        char name[S5_PLUGIN_NAME_MAX];
        dl_copy_zstr(name, sizeof(name), buf, 32u);
        const uint8_t *s5p = buf + 32u;
        uint32_t s5p_len = s_rx_off - 32u;

        uint32_t slot = 0xFFFFFFFFu;
        uint32_t load_base = 0u;
        int32_t  init_rc = 0;
        int st = s5_plugin_hot_load(name, s5p, s5p_len, &slot, &load_base, &init_rc);

        uint32_t persisted = 0u;
        if (st == (int)S5_PLG_OK && (s_cmd_snap.param[0] & S5_DEVLINK_PUSH_FLAG_PERSIST)) {
            char sd_path[64];
            sd_path[0] = (g_plugin_ledger.list_drive == 1u) ? 'B' : 'A';
            sd_path[1] = ':'; sd_path[2] = '\\';
            sd_path[3] = 'M'; sd_path[4] = 'O'; sd_path[5] = 'D'; sd_path[6] = 'S'; sd_path[7] = '\\';
            dl_copy_zstr(sd_path + 8u, (uint32_t)sizeof(sd_path) - 8u, (const uint8_t *)name, 32u);
            if (dl_validate_sd_path(sd_path, 1)) {
                s5_file_mkdir_parents(sd_path);
                if (s5_file_write_all(sd_path, s5p, s5p_len) == S5_OK)
                    persisted = 1u;
            }
        }

        if (st == (int)S5_PLG_OK) {
            S5_LOG("[devlink] hot_load OK\n");
            s5_ui_toast("CORE.devlink.loaded", 1500u);
        } else {
            S5_LOG("[devlink] hot_load FAIL\n");
        }

        uint32_t pars[5] = {
            (uint32_t)st, load_base, slot, (uint32_t)init_rc, persisted
        };
        dl_reply_now((st == (int)S5_PLG_OK) ? S5_PTP_RC_OK : S5_PTP_RC_GENERAL_ERROR, pars, 5u);
        return;
    }

    if (s_active_op == S5_PTP_OP_UNLOAD_PLUGIN) {
        if (s_rx_off == 0u) {
            dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
            return;
        }
        char name[S5_PLUGIN_NAME_MAX];
        dl_copy_zstr(name, sizeof(name), buf, (s_rx_off < 32u) ? s_rx_off : 32u);
        int rc = s5_plugin_unload(name);
        if (rc == S5_OK) {
            S5_LOG("[devlink] unload OK\n");
            s5_ui_toast("CORE.devlink.unloaded", 1500u);
        }
        uint32_t pars[1] = { (uint32_t)((rc == S5_OK) ? 0u : 1u) };
        dl_reply_now((rc == S5_OK) ? S5_PTP_RC_OK : S5_PTP_RC_OBJ_NOT_FOUND, pars, 1u);
        return;
    }

    if (s_active_op == S5_PTP_OP_FILE_WRITE) {
        uint32_t flags = s_cmd_snap.param[1];
        if (flags == 0u) {
            /* Legacy single-shot mode: [path[64] | data] with auto-mkdir + close */
            flags = S5_DEVLINK_FWR_OPEN | S5_DEVLINK_FWR_CLOSE | S5_DEVLINK_FWR_MKDIR;
        }

        const uint8_t *data = buf;
        uint32_t dlen = s_rx_off;

        s5_mutex_lock(&s_wr_lock);
        if (flags & S5_DEVLINK_FWR_OPEN) {
            if (s_wr_open) {
                uint32_t old_fd = s_wr_fd;
                s_wr_open = 0u;
                s_wr_fd   = 0u;
                s5_file_stream_close(old_fd);
            }
            if (s_rx_off < 64u) {
                s5_mutex_unlock(&s_wr_lock);
                dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
                return;
            }
            char path[64];
            dl_copy_zstr(path, sizeof(path), buf, 64u);
            if (!dl_validate_sd_path(path, 1)) {
                s5_mutex_unlock(&s_wr_lock);
                dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
                return;
            }
            uint32_t fd = 0u;
            int orc = s5_file_stream_open(path, (flags & S5_DEVLINK_FWR_MKDIR) ? 1 : 0, &fd);
            if (orc != S5_OK) {
                s5_mutex_unlock(&s_wr_lock);
                uint32_t pars[2] = { 1u, 0u };
                dl_reply_now(S5_PTP_RC_GENERAL_ERROR, pars, 2u);
                return;
            }
            s_wr_fd   = fd;
            s_wr_open = 1u;
            data      = buf + 64u;
            dlen      = s_rx_off - 64u;
        } else {
            if (!(flags & (S5_DEVLINK_FWR_CONT | S5_DEVLINK_FWR_CLOSE)) || !s_wr_open) {
                s5_mutex_unlock(&s_wr_lock);
                dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
                return;
            }
        }

        int wrc = S5_OK;
        if (dlen > 0u)
            wrc = s5_file_stream_write(s_wr_fd, data, dlen);
        if (wrc != S5_OK || (flags & S5_DEVLINK_FWR_CLOSE)) {
            if (s_wr_open) {
                uint32_t old_fd = s_wr_fd;
                s_wr_open = 0u;
                s_wr_fd   = 0u;
                s5_file_stream_close(old_fd);
            }
        }
        s5_mutex_unlock(&s_wr_lock);

        uint32_t pars[2] = { (uint32_t)((wrc == S5_OK) ? 0u : 1u), (wrc == S5_OK) ? dlen : 0u };
        dl_reply_now((wrc == S5_OK) ? S5_PTP_RC_OK : S5_PTP_RC_GENERAL_ERROR, pars, 2u);
        return;
    }

    if (s_active_op == S5_PTP_OP_SET_PATH) {
        if (s_rx_off == 0u) {
            dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
            return;
        }
        char path[64];
        dl_copy_zstr(path, sizeof(path), buf, (s_rx_off < 64u) ? s_rx_off : 64u);
        if (!dl_validate_sd_path(path, 0)) {
            dl_reply_now(S5_PTP_RC_INVALID_PARAM, 0, 0u);
            return;
        }
        dl_copy_zstr(s_staged_path, sizeof(s_staged_path), (const uint8_t *)path, 64u);
        dl_reply_now(S5_PTP_RC_OK, 0, 0u);
        return;
    }

    dl_reply_now(S5_PTP_RC_OP_NOT_SUPPORTED, 0, 0u);
}

/* ========================== Main PTP Hook Handler ========================== */

void s5_devlink_handle_msg(S5PtpMsg *msg) {
    if (!msg || msg->type != 4u) {
        tr_fwd_stock(msg);
        return;
    }

    uint32_t mid = msg->msg_id;
    S5PtpHdr *cmd = tr_cmd_hdr();

    /* 1. New PTP Command Block arrived (0x0009C037) */
    if (mid == S5_PTP_MSG_CMD) {
        uint16_t op = cmd->opcode;
        if (op != S5_PTP_OP_FILE_WRITE && s_wr_open)
            dl_close_wr_stream();
        if (op < S5_PTP_OP_DEVLINK_MIN || op > S5_PTP_OP_DEVLINK_MAX) {
            s_active_op = 0u;
            s_phase     = DL_PHASE_IDLE;
            tr_fwd_stock(msg);
            return;
        }

        s_active_op   = op;
        s_cmd_snap    = *cmd;
        s_rx_off      = 0u;
        s_rx_expected = 0u;
        s_rx_chunks   = 0u;
        s_rx_overflow = 0u;

        switch (op) {
        case S5_PTP_OP_PING:
            dl_exec_ping();
            return;
        case S5_PTP_OP_LEDGER:
            dl_exec_ledger();
            return;
        case S5_PTP_OP_LOG_READ:
            dl_exec_log_read(s_cmd_snap.param[0]);
            return;
        case S5_PTP_OP_MEM_READ:
            dl_exec_mem_read(s_cmd_snap.param[0], s_cmd_snap.param[1]);
            return;
        case S5_PTP_OP_KEY_INJECT: {
            int rc = s5_ui_inject_key(s_cmd_snap.param[0]);
            dl_reply_now((rc == S5_OK) ? S5_PTP_RC_OK : S5_PTP_RC_DEVICE_BUSY, 0, 0u);
            return;
        }
        case S5_PTP_OP_PHYS_KEY: {
            uint32_t bank = s_cmd_snap.param[0];
            uint32_t mask = s_cmd_snap.param[1];
            uint32_t ms   = s_cmd_snap.param[2];
            uint16_t ptp_rc;
            if (bank == S5_KEY_REMOTE_CTRL_BANK && mask == 0u) {
                if (ms == 0u) {
                    ptp_rc = S5_PTP_RC_OK;
                } else if (ms == 1u) {
                    s5_key_remote_abort();
                    ptp_rc = S5_PTP_RC_OK;
                } else {
                    ptp_rc = S5_PTP_RC_INVALID_PARAM;
                }
            } else {
                if (ms > S5_KEY_REMOTE_MAX_MS) ms = S5_KEY_REMOTE_MAX_MS;
                int rc = s5_key_remote_press(bank, mask, ms);
                if (rc == S5_OK)            ptp_rc = S5_PTP_RC_OK;
                else if (rc == S5_ERR_BUSY) ptp_rc = S5_PTP_RC_DEVICE_BUSY;
                else                        ptp_rc = S5_PTP_RC_INVALID_PARAM;
            }
            uint32_t pend = s5_key_remote_pending();
            dl_reply_now(ptp_rc, &pend, 1u);
            return;
        }
        case S5_PTP_OP_SCREEN_GRAB:
            dl_exec_screen_grab(s_cmd_snap.param[0], s_cmd_snap.param[1], s_cmd_snap.param[2]);
            return;
        case S5_PTP_OP_FILE_READ:
            dl_exec_file_read(s_cmd_snap.param[0], s_cmd_snap.param[1]);
            return;
        case S5_PTP_OP_PUSH_PLUGIN:
        case S5_PTP_OP_UNLOAD_PLUGIN:
        case S5_PTP_OP_FILE_WRITE:
        case S5_PTP_OP_SET_PATH:
            s_phase = DL_PHASE_DATA_OUT;
            tr_arm_data_out();
            return;
        default:
            dl_reply_now(S5_PTP_RC_OP_NOT_SUPPORTED, 0, 0u);
            return;
        }
    }

    /* 2. Data-IN completion OR Data-OUT chunk arrival (0x0009C038 / 0x0009C03C / 0x0009C05A) */
    if (s_active_op != 0u &&
        (mid == S5_PTP_MSG_DATA_RX_A || mid == S5_PTP_MSG_DATA_RX_B || mid == S5_PTP_MSG_DATA_DONE)) {
        const S5PtpRxInfo *rx = (const S5PtpRxInfo *)msg->param;

        if (s_phase == DL_PHASE_DATA_IN) {
            if (!rx || rx->is_last) {
                dl_reply_now(s_pending_rc, s_pending_par, s_pending_npar);
            }
            return;
        }

        if (s_phase == DL_PHASE_DATA_OUT) {
            if (!rx) {
                if (s_active_op == S5_PTP_OP_FILE_WRITE)
                    dl_close_wr_stream();
                dl_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
                return;
            }
            uint32_t cap = 0u;
            uint8_t *dst = tr_stage_buf(&cap);
            const uint8_t *src = (const uint8_t *)(uintptr_t)rx->buf_va;
            uint32_t len = rx->len;

            if (s_rx_chunks == 0u) {
                if (len < 12u || !src) {
                    s_rx_overflow = 1u;
                    len = 0u;
                } else {
                    uint32_t clen = 0u;
                    __builtin_memcpy(&clen, src, 4u);
                    if (clen < 12u) {
                        s_rx_overflow = 1u;
                        s_rx_expected = 0u;
                        len = 0u;
                    } else {
                        s_rx_expected = clen - 12u;
                        src += 12u;
                        len -= 12u;
                    }
                }
            }
            s_rx_chunks++;

            if (len > 0u && !s_rx_overflow) {
                if (!dst || !src || s_rx_off > cap || len > cap - s_rx_off) {
                    s_rx_overflow = 1u;
                } else {
                    __builtin_memcpy(dst + s_rx_off, src, len);
                    s_rx_off += len;
                }
            }

            if (rx->is_last) {
                if (!s_rx_overflow && s_rx_expected > 0u && s_rx_off < s_rx_expected) {
                    if (s_active_op == S5_PTP_OP_FILE_WRITE)
                        dl_close_wr_stream();
                    dl_reply_now(S5_PTP_RC_GENERAL_ERROR, 0, 0u);
                    return;
                }
                if (!s_rx_overflow && s_rx_off > s_rx_expected)
                    s_rx_off = s_rx_expected;
                dl_finish_data_out();
            } else {
                tr_arm_data_out();
            }
            return;
        }
    }

    /* 3. Response Phase completed (0x0009C05B): reset our state & let stock re-arm Bulk-OUT! */
    if (mid == S5_PTP_MSG_RESP_DONE && s_active_op != 0u) {
        s_active_op = 0u;
        s_phase     = DL_PHASE_IDLE;
        tr_fwd_stock(msg);
        return;
    }

    tr_fwd_stock(msg);
}

#ifndef S5_HOST_TEST
static void devlink_hook_ptp_msg(S5PtpMsg *msg) {
    s5_devlink_handle_msg(msg);
}
#endif

void s5_devlink_poll_heal(void) {
#ifndef S5_HOST_TEST
    if (s_custom_tr) return;
    if (!s5_trylock_acquire(&s_poll_heal_lock)) return;
    /* 09_postboot5.bin (0x07F07000) is DMA-loaded asynchronously by TID 254, which only
     * runs core-local DCCISW after DMA. Invalidate L1 D-Cache before reading both the
     * "LOAD" header magic and the BL callsite so CPU0 never pins pre-DMA zeroes. */
    s5_dcache_clean_inv(S5_PB5_BASE_ADDR, 4u);
    if (*(const volatile uint32_t *)(uintptr_t)S5_PB5_BASE_ADDR != S5_PB_LOAD_MAGIC) {
        s5_trylock_release(&s_poll_heal_lock);
        return;
    }
    /* Trigger when exact stock `bl 0x07F81578` (0xF89BF018) is present, or when a
     * live current-boot plugin already owns a site at S5_VA_PTP_MSG_CALLSITE.
     * If retained DRAM holds a stale orphaned Luminol BL from a prior boot (e.g.
     * after firmware update / hw_reboot without battery pull), heal it back to
     * exact stock `bl 0x07F81578` first so s_next_ptp_msg never chains to dead code!
     * Use two aligned uint16_t reads (0x07F6943E is 4n+2 halfword-aligned). */
    s5_dcache_clean_inv(S5_VA_PTP_MSG_CALLSITE, 4u);
    const volatile uint16_t *pw = (const volatile uint16_t *)(uintptr_t)S5_VA_PTP_MSG_CALLSITE;
    uint32_t w = (uint32_t)pw[0] | ((uint32_t)pw[1] << 16);
    if (s_hk_ptp == S5_HOOK_INVALID_ID && w != S5_PTP_MSG_CALLSITE_STOCK) {
        if (s5_hook_heal_stale_bl(S5_VA_PTP_MSG_CALLSITE, S5_PTP_MSG_CALLSITE_STOCK) > 0) {
            S5_LOG("[devlink] healed stale ptp bl\n");
            w = S5_PTP_MSG_CALLSITE_STOCK;
        }
    }
    if (w == S5_PTP_MSG_CALLSITE_STOCK ||
        (s_hk_ptp == S5_HOOK_INVALID_ID && s5_hook_has_site(S5_VA_PTP_MSG_CALLSITE))) {
        int was_hooked = (s_hk_ptp != S5_HOOK_INVALID_ID);
        if (was_hooked) {
            if (s5_hook_remove(s_hk_ptp) != S5_HOOK_OK) {
                s5_trylock_release(&s_poll_heal_lock);
                return;
            }
            s_hk_ptp = S5_HOOK_INVALID_ID;
        }
        /* Core-owned hook: hook_resolve_owner() auto-assigns -1 without racing s_hook_loading_owner */
        if (s5_hook_bl(S5_VA_PTP_MSG_CALLSITE, (void *)devlink_hook_ptp_msg,
                       &s_hk_ptp, (void **)&s_next_ptp_msg) == S5_HOOK_OK) {
            s_ptp_heals++;
            S5_LOG("[devlink] usb ptp hook active\n");
        }
    }
    s5_trylock_release(&s_poll_heal_lock);
#endif
}

void s5_devlink_set_transport(const S5DevLinkTransport *tr) {
    s_custom_tr = tr;
}

void s5_devlink_init(void) {
    s5_trylock_init(&s_poll_heal_lock);
    s5_mutex_init(&s_wr_lock);
    s_hk_ptp       = S5_HOOK_INVALID_ID;
    s_next_ptp_msg = 0;
    s_ptp_heals    = 0u;
    s_active_op    = 0u;
    s_phase        = DL_PHASE_IDLE;
    s_rx_off       = 0u;
    s_rx_expected  = 0u;
    s_rx_chunks    = 0u;
    s_rx_overflow  = 0u;
    s_staged_path[0] = '\0';
    s_wr_fd        = 0u;
    s_wr_open      = 0u;
    s5_devlink_poll_heal();
}

void s5_devlink_flush_pre_poweroff(void) {
    /* Called BEFORE SD unmount (pre-EEPROM flush): bounded lock so power-off never deadlocks */
    dl_close_wr_stream_ex(1);
}

void s5_devlink_shutdown(void) {
    dl_close_wr_stream();
    if (s_hk_ptp != S5_HOOK_INVALID_ID) {
        (void)s5_hook_remove(s_hk_ptp);
        s_hk_ptp = S5_HOOK_INVALID_ID;
    }
    s_next_ptp_msg = 0;
    s_active_op    = 0u;
    s_phase        = DL_PHASE_IDLE;
}

void s5_devlink_shutdown_poweroff(void) {
    /* dram_sleep runs AFTER SD unmount: NEVER call s5_fw_fs_close() here!
     * Core's s5_hook_remove_all_poweroff() restores s_hk_ptp cleanly. */
    s_wr_open      = 0u;
    s_wr_fd        = 0u;
    s_hk_ptp       = S5_HOOK_INVALID_ID;
    s_next_ptp_msg = 0;
    s_active_op    = 0u;
    s_phase        = DL_PHASE_IDLE;
}
