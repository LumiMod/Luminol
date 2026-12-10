/* Video Noise-Reduction / Sharpening Disable Plugin: nroff.s5p (strict FAT32 8.3)
 *
 * Purpose
 * -------
 * Gives the DC-S5 a conservative, reversible "0% video NR + sharpening" option.
 * It is a standalone Luminol plugin; it is intentionally NOT merged into
 * v_patch. The shared patch core lives in plugins/nroff_inc/nroff_core.h so a
 * future v_patch build can reuse the exact same table without copy/paste.
 *
 * Where the idea and the patch table come from
 * --------------------------------------------
 * - Lightbulb (S5M2 / MC8223) proves the product idea: a one-switch "turn off
 *   video NR / sharpening" control is useful. Its AArch64 code and S5M2
 *   addresses are NOT used here (incompatible CPU, firmware and ISP).
 * - S5 Unlocker (MIT, S5 V2.90) publishes the concrete 12-halfword CINEMA_U16
 *   table for the S5. This plugin implements those same target addresses with
 *   its own Luminol lifecycle, anchors, cache maintenance and restore path.
 *   Copyright (c) 2026 Riley Deacon (rileydeacon.com); full MIT notice in
 *   THIRD_PARTY_NOTICES.md at the repository root.
 *
 * Safety model (deliberately conservative)
 * ----------------------------------------
 * 1. BOOT-TIME ONLY. The UI switch is a request; the actual code patch is
 *    applied once in on_config_ready() before the camera UI/video pipeline is
 *    live. Changing the switch only persists the request and says
 *    "restart to take effect". This avoids patching running video code while
 *    recording or previewing.
 * 2. FAIL CLOSED. Before any write, verify the MC801 V2.90 model string and
 *    every target halfword is either the exact stock value or our exact patch
 *    value. Any unknown byte => no write, status shows an error.
 * 3. TINY, IDEMPOTENT WRITES. Each site is written in an order that keeps every
 *    intermediate instruction stream valid; each write is followed by
 *    D-cache clean/invalidate and I-cache sync on all cores. Re-running apply
 *    or restore is safe.
 * 4. RESTORE ON EXIT. on_deinit() restores stock bytes on power-off, and on a
 *    hot-unload when the camera is not in Live View. It refuses while movie
 *    recording is active, and refuses a hot-unload in Live View (the patch
 *    stays in RAM; the next boot with the switch OFF restores stock).
 * 5. RAM ONLY. No EEPROM, NAND or flash write. A battery pull/cold boot
 *    returns the camera to stock firmware code.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"
#include "nroff_inc/nroff_core.h"

#define FOURCC_NROF                 0x464F524Eu /* "NROF" */
#define NROF_DIAG_MAGIC             0x3146524Eu /* "NRF1" */
#define NROF_REC_FLAG_VA            0x0B3939D8u /* u8: 1 = actively recording movie */

#define NROF_RC_IDLE                0u
#define NROF_RC_APPLIED             1u
#define NROF_RC_RESTORED            2u
#define NROF_RC_ALREADY             3u
#define NROF_RC_DISABLED            4u
#define NROF_RC_DEINIT_RESTORED     20u
#define NROF_RC_DEINIT_SKIP_REC     21u
#define NROF_RC_DEINIT_SKIP_LIVE    22u

/* QEMU-readable telemetry. Non-static so a test can find it in the ELF. */
typedef struct {
    uint32_t magic;
    uint32_t enabled;
    uint32_t applied;
    uint32_t rc;
    uint32_t bad_site;
    uint32_t ready;
    uint32_t deinit_count;
    uint32_t restore_count;
} NrofDiag;

static NrofDiag g_nrof_diag;

static const S5SysSvc *s_sys = 0;
static const S5UiSvc  *s_ui  = 0;
static const S5KeySvc *s_key = 0;
static const S5KvSvc  *s_kv  = 0;
static S5KvHandle      s_kv_h = S5_KV_INVALID_HANDLE;
static NrofCoreCtx     s_core;
static int32_t         s_enabled = 0; /* persisted UI request, default OFF */
static int32_t         s_applied = 0; /* patch currently present in RAM */
static int32_t         s_ready   = 0; /* on_config_ready completed */

static inline uint8_t nrof_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)(va & 0x7FFFFFFFu);
}

static int nrof_is_recording(void) {
    return (nrof_rd8(NROF_REC_FLAG_VA) != 0u) ? 1 : 0;
}

/* Only used for on_deinit(UNLOAD): do not rewrite code while Live View is
 * running. Power-off is allowed because the shutdown path has stopped video. */
static int nrof_is_live_view(void) {
    if (!s_key || !s_key->get_screen_state)
        return 0;
    S5ScreenState st;
    (void)s_key->get_screen_state(&st);
    return st.is_live_shooting ? 1 : 0;
}

static void nrof_copy_core_diag(void) {
    if (s_core.rc != NROF_CORE_RC_OK)
        g_nrof_diag.rc = s_core.rc;
    if (s_core.bad_site != 0xFFFFFFFFu)
        g_nrof_diag.bad_site = s_core.bad_site;
}

static void nrof_diag_reset(void) {
    uint8_t *p = (uint8_t *)&g_nrof_diag;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(g_nrof_diag); ++i)
        p[i] = 0u;
    g_nrof_diag.magic = NROF_DIAG_MAGIC;
    g_nrof_diag.bad_site = 0xFFFFFFFFu;
}

/* ========================= UI callbacks ========================= */

static int32_t nrof_get_enabled(void *ctx) {
    (void)ctx;
    return s_enabled;
}

/* The generic UI save only runs when the menu is closed. A user may toggle the
 * switch and then power off while the menu is still open, which used to throw
 * the boot request away. Persist the same "_ui.1" key immediately so the next
 * boot sees the request even in that path. */
static void nrof_persist_enabled(int32_t v) {
    if (!s_kv || !s_kv->set_i32 || s_kv_h == S5_KV_INVALID_HANDLE)
        return;
    if (s_kv->set_i32(s_kv_h, "_ui.1", v) == S5_KV_OK && s_kv->flush)
        (void)s_kv->flush();
}

static void nrof_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    int32_t nv = (v != 0) ? 1 : 0;
    if (nv == s_enabled)
        return;

    s_enabled = nv;
    g_nrof_diag.enabled = (uint32_t)nv;
    nrof_persist_enabled(nv);

    if (s_ready && s_ui && s_ui->is_open && s_ui->is_open()) {
        s_ui->invalidate();
        if (s_ui->toast) {
            if (nv)
                s_ui->toast("已开启：重启相机后生效", 1800u);
            else
                s_ui->toast("已关闭：重启相机后恢复原厂", 1800u);
        }
    }
}

static void nrof_fmt_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || max_len < 4u)
        return;
    buf[0] = '\0';

    uint32_t rc = g_nrof_diag.rc;
    if (rc == NROF_CORE_RC_MODEL_BAD || rc == NROF_CORE_RC_ANCHOR_BAD) {
        s5_str_append(buf, &pos, max_len, "未生效：固件不匹配");
    } else if (rc == NROF_CORE_RC_WRITE_FAIL) {
        s5_str_append(buf, &pos, max_len, "写入失败，请重启检查");
    } else if (rc == NROF_RC_DEINIT_SKIP_REC) {
        s5_str_append(buf, &pos, max_len, "已生效（录制中，暂不还原）");
    } else if (rc == NROF_RC_DEINIT_SKIP_LIVE) {
        s5_str_append(buf, &pos, max_len, "已生效（取景中，下次开机还原）");
    } else if (g_nrof_diag.applied) {
        if (s_enabled)
            s5_str_append(buf, &pos, max_len, "已生效（本次开机）");
        else
            s5_str_append(buf, &pos, max_len, "已生效（重启后恢复原厂）");
    } else if (s_enabled) {
        s5_str_append(buf, &pos, max_len, "等待重启后生效");
    } else {
        s5_str_append(buf, &pos, max_len, "关闭（原厂画质）");
    }
}

static void nrof_fmt_note(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || max_len < 4u)
        return;
    buf[0] = '\0';
    s5_str_append(buf, &pos, max_len, "只改视频 NR/锐化；开关重启生效");
}

/* ========================= ABI v3 lifecycle ========================= */

static int nrof_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_ui  = (const S5UiSvc  *)ctx->query_service(S5_SVC_UI,  1u);
    s_key = (const S5KeySvc *)ctx->query_service(S5_SVC_KEY, 1u);
    s_kv  = (const S5KvSvc  *)ctx->query_service(S5_SVC_KV,  1u);
    s_kv_h = (s_kv && s_kv->open_self) ? s_kv->open_self() : S5_KV_INVALID_HANDLE;
    if (!s_sys || !s_ui)
        return -1;

    s_enabled = 0;
    s_applied = 0;
    s_ready   = 0;
    s_core.dcache_clean_inv = s_sys->dcache_clean_inv;
    s_core.icache_sync_smp = s_sys->icache_sync_smp;
    s_core.bad_site = 0xFFFFFFFFu;
    s_core.rc = NROF_CORE_RC_OK;
    nrof_diag_reset();

    S5UiHandle l1 = s_ui->add_l1_tab("视频降噪", FOURCC_NROF);
    if (l1 < 0)
        return -2;

    static const S5UiItemSpec items[3] = {
        {
            .plugin_fourcc = FOURCC_NROF,
            .item_id       = 1u,
            .kind          = S5_UI_TOGGLE,
            .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label         = "关闭视频降噪和锐化",
            .get_val       = nrof_get_enabled,
            .set_val       = nrof_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_NROF,
            .item_id       = 2u,
            .kind          = S5_UI_INFO,
            .flags         = S5_UI_FLAG_HIGHLIGHT_ON,
            .label         = "当前状态",
            .format_val    = nrof_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_NROF,
            .item_id       = 3u,
            .kind          = S5_UI_INFO,
            .flags         = S5_UI_FLAG_NONE,
            .label         = "说明",
            .format_val    = nrof_fmt_note,
        },
    };

    for (uint32_t i = 0u; i < 3u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -3 - (int)i;
    }

    s_sys->log_str("[nroff] video NR/sharpening switch ready (boot-time patch, default OFF)\n");
    return 0;
}

static void nrof_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (!s_sys)
        return;

    g_nrof_diag.ready = 1u;
    g_nrof_diag.enabled = (uint32_t)s_enabled;
    s_ready = 1;
    s_core.rc = NROF_CORE_RC_OK;
    s_core.bad_site = 0xFFFFFFFFu;

    /* Never touch code on a non-MC801 / unknown firmware. */
    if (!nrof_core_model_ok()) {
        s_core.rc = NROF_CORE_RC_MODEL_BAD;
        nrof_copy_core_diag();
        return;
    }
    if (!nrof_core_check(&s_core)) {
        nrof_copy_core_diag();
        return;
    }

    if (s_enabled) {
        if (nrof_core_all_are(1)) {
            s_applied = 1;
            g_nrof_diag.rc = NROF_RC_ALREADY;
        } else if (nrof_core_apply(&s_core)) {
            s_applied = 1;
            g_nrof_diag.rc = NROF_RC_APPLIED;
        } else {
            s_applied = 0;
            nrof_copy_core_diag();
        }
    } else {
        if (nrof_core_all_are(0)) {
            s_applied = 0;
            g_nrof_diag.rc = NROF_RC_DISABLED;
        } else if (nrof_core_restore(&s_core)) {
            s_applied = 0;
            g_nrof_diag.rc = NROF_RC_RESTORED;
        } else {
            s_applied = 0;
            nrof_copy_core_diag();
        }
    }
    g_nrof_diag.applied = (uint32_t)s_applied;
}

static void nrof_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_ready = 0;
    g_nrof_diag.deinit_count++;
    s_core.rc = NROF_CORE_RC_OK;
    s_core.bad_site = 0xFFFFFFFFu;

    if (!s_sys || !nrof_core_model_ok() || !nrof_core_check(&s_core)) {
        nrof_copy_core_diag();
        return;
    }
    if (!nrof_core_any_patched()) {
        s_applied = 0;
        g_nrof_diag.applied = 0u;
        return;
    }

    /* Restoring code while the encoder is actively recording is the one case
     * we refuse: the patch stays in RAM and a later boot restores stock. */
    if (nrof_is_recording()) {
        g_nrof_diag.rc = NROF_RC_DEINIT_SKIP_REC;
        return;
    }

    /* A DevLink hot-unload can happen while Live View is running. Do not
     * rewrite video code there; a later boot with the switch OFF restores. */
    if (reason == S5_DEINIT_UNLOAD && nrof_is_live_view()) {
        g_nrof_diag.rc = NROF_RC_DEINIT_SKIP_LIVE;
        return;
    }

    if (nrof_core_restore(&s_core)) {
        s_applied = 0;
        g_nrof_diag.applied = 0u;
        g_nrof_diag.restore_count++;
        g_nrof_diag.rc = NROF_RC_DEINIT_RESTORED;
    } else {
        nrof_copy_core_diag();
    }
}

static const S5PluginDesc g_nrof_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "nroff",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = nrof_on_register,
    .on_config_ready = nrof_on_config_ready,
    .on_deinit       = nrof_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_nrof_desc;
}
