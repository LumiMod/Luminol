/* Lumix DC-S5 (V2.9) DevKit Dynamic UI Manager
 *
 * Responsibilities:
 *   1. Runtime UI Registration Registry (Pages, 6 Standard Widgets, HUDs)
 *      - Strict LIST.TXT + init()-call registration ordering
 *      - Automatic owner-slot rollback if a plugin's s5_plugin_init() fails
 *      - Runtime unregister & dynamic is_visible() filtering
 *   2. 3-Level Navigation Stack & 6-Row Windowed Pagination
 *   3. 3-Tier Dynamic Refresh Engine:
 *      - L1: Event-driven immediate commit_ui() (0% idle CPU/GPU)
 *      - L2: Plugin/Hook Push via s5_ui_invalidate() (50ms throttle)
 *      - L3: Periodic Live Ticker (default cap 10Hz=100ms, per-item min 50ms=20Hz)
 *            with FNV-1a content dirty-diff suppression
 *   4. Pure-C Dynamic Hook Wiring (ZERO NAND patches, ZERO naked assembly):
 *      - 0x0685942A (Setup -> Others -> Online Manual -> "Luminol")
 *      - 0x06642F5C (Physical key poll ticker)
 *      - 0x0663EB5A / 0x0663E87E / 0x0663FE34 / 0x0663E3A6 (4-way anti-penetration)
 *      - 0x064759C6 (Soft key dispatch for QEMU / serial test injection)
 *      - 0x06475BCC (uiTSK001 rear touch dispatch)
 *      - 0x064C3CDA (eglSwapBuffers OpenVG overlay)
 *   5. Unified Key-Value Config Persistence via s5_kv (A:\S5_UD_A.BIN / S5_UD_B.BIN)
 */
#include "s5_ui_abi.h"
#include "s5_key_abi.h"
#include "s5_plugin_abi.h"
#include "s5_kv_abi.h"
#include "s5_sdk.h"
#include "common/s5_bits.h"

#define VA_ONLINE_MANUAL_CALL   0x0685942Au
#define VA_SOFT_KEY_CALL        0x064759C6u
#define VA_UI_HEARTBEAT_CALL    0x06475E62u /* uiTSK loop BL 0x06832C1C (runs ~100 Hz even when idle!) */
#define VA_PHYS_KEY_GATE_CALL   0x06642F5Cu
#define VA_UI_TOUCH_MSG_CALL    0x06475BCCu
#define VA_RTOS_SYSTIM_MS       0x08AB6394u /* Real-HW verified 1,000 Hz 1 ms monotonic SYSTIM counter */
#define VA_PHYS_DISPATCH_MAIN   0x0663EB5Au
#define VA_PHYS_DISPATCH_REP    0x0663E87Eu
#define VA_PHYS_DISPATCH_ALT    0x0663FE34u
#define VA_PHYS_DISPATCH_DIAL   0x0663E3A6u
#define VA_EGL_TERMINATE        0x064C111Cu
#define VA_EGL_DESTROY_CONTEXT  0x064C33EEu
#define VA_EGL_SWAP_BUFFERS     0x064C3CDAu
#define VA_OSD_GET_CHAR         0x073636ACu
#define VA_OSD_GET_STR          0x073636F2u

#define S5_OSD_STR_ID_ONLINE_MANUAL 0x084Au /* 2,122: 在线使用手册 / 線上手冊 / Online Manual */

#define S5_UI_FOURCC_SYS        0x53595335u /* "5SYS" */

#define S5_UI_PAGE_LEVEL_SUBPAGE  0u /* Standalone subpage pushed from S5_UI_SUBPAGE */
#define S5_UI_PAGE_LEVEL_L1       1u /* Left primary vertical rail tab (一级菜单) */
#define S5_UI_PAGE_LEVEL_L2       2u /* Left secondary vertical rail tab (二级菜单) */

typedef struct {
    uint8_t     used;
    int8_t      owner_slot;
    int8_t      parent_page; /* -1 for L1/subpage, or L1 handle for L2 */
    uint8_t     level;       /* S5_UI_PAGE_LEVEL_* */
    uint32_t    plugin_fourcc;
    const char *title;
} S5UiPageSlot;

typedef struct {
    uint8_t      used;
    int8_t       owner_slot;
    uint8_t      page_id;
    uint8_t      pad;
    uint32_t     last_check_ms;
    uint32_t     last_hash;
    uint8_t      has_hash;
    uint8_t      pad2[3];
    S5UiItemSpec spec;
} S5UiItemSlot;

typedef struct {
    uint8_t     used;
    int8_t      owner_slot;
    uint8_t     visible;
    uint8_t     pad;
    uint32_t    last_check_ms;
    S5UiHudSpec spec;
} S5UiHudSlot;

typedef struct {
    S5UiHandle page;
    uint32_t   cursor;
    uint32_t   scroll_top;
} S5UiNavFrame;

S5UiRuntimeState g_ui_state;
S5UiDiagState    g_ui_diag;

static S5UiPageSlot s_pages[S5_UI_MAX_PAGES];
static S5UiItemSlot s_items[S5_UI_MAX_ITEMS];
static S5UiHudSlot  s_huds[S5_UI_MAX_HUDS];
static S5UiNavFrame s_nav[S5_UI_NAV_DEPTH];
#ifndef S5_HOST_TEST
static char         s_diag_buf[3072];
static uint32_t     s_last_diag_flush_ms = 0u;
#endif

static int32_t  s_loading_owner = -1;
static uint32_t s_last_commit_ms = 0u;
static volatile uint32_t s_ui_cb_depth = 0u;

int s5_ui_is_cb_active(void) {
    s5_dmb_sy();
    return s_ui_cb_depth != 0u;
}
#ifndef S5_HOST_TEST
static uint32_t s_poll_seq = 0u;
static uint32_t s_last_consumed_seq = 0u;
static uint32_t s_key_dispatched_seq = 0u;
static uint32_t s_hud_blocked_seq = 0u;
static uint32_t s_open_guard_until_ms = 0u;
static uint32_t s_last_hw_ms = 0u;
static uint32_t s_last_hb_ms = 0u;
static uint8_t  s_hw_ms_init = 0u;
static uint8_t  s_hb_div     = 0u;
#endif

static char     s_toast_msg[S5_UI_TOAST_MAX];
static uint32_t s_toast_expire_ms = 0u;

static S5UiDialogView s_dialog;
static void          *s_dialog_ctx = 0;
static void         (*s_dialog_cb)(void *ctx, int32_t btn_idx) = 0;
static S5UiDrawerView s_drawer;
static S5UiHelpView   s_help;
static uint8_t        s_disp_sticky = 0u;

static S5UiHandle     s_mgr_vis_ids[S5_UI_MAX_ITEMS];
static char           s_plg_dlg_msg[S5_UI_DIALOG_MSG_MAX];
static char           s_key_learn_msg[S5_UI_DIALOG_MSG_MAX];
static char           s_key_toast_buf[S5_UI_TOAST_MAX];
static S5KeyHandle    s_learn_target_act = S5_KEY_INVALID_HANDLE;
static uint8_t        s_ui_theme = S5_UI_THEME_S5_SUBPAGE;

/* Left-rail focus & selection state (L1 primary rail + optional L2 secondary rail + right list) */
static uint8_t        s_focus_zone = S5_UI_FOCUS_LIST;
static uint8_t        s_l1_sel     = 0u;
static uint8_t        s_l1_scroll  = 0u;
static uint8_t        s_l2_sel     = 0u;
static uint8_t        s_l2_scroll  = 0u;
static uint32_t       s_touch_epoch = 1u;

#ifndef S5_HOST_TEST
/* Dynamic hook next pointers & IDs */
typedef void     (*online_manual_fn)(uint32_t mode, uint32_t flag);
typedef void     (*soft_key_fn)(uint32_t *ev);
typedef void     (*ui_heartbeat_fn)(void);
typedef int      (*phys_gate_fn)(void);
typedef void     (*phys_disp_fn)(uint32_t *pkt);
typedef uint32_t (*egl_term_fn)(uint32_t dpy);
typedef uint32_t (*egl_destroy_ctx_fn)(uint32_t dpy, uint32_t ctx);
typedef uint32_t (*egl_swap_fn)(uint32_t dpy, uint32_t surf);
typedef const uint16_t *(*osd_get_str_fn)(uint32_t str_id);
typedef uint16_t (*osd_get_char_fn)(uint32_t str_id, uint32_t char_idx);
typedef void     (*ui_touch_msg_fn)(uint16_t *packet);

static online_manual_fn   s_next_online_manual = 0;
static soft_key_fn        s_next_soft_key      = 0;
static ui_heartbeat_fn    s_next_ui_heartbeat  = 0;
static phys_gate_fn       s_next_phys_gate     = 0;
static phys_disp_fn       s_next_phys_main     = 0;
static phys_disp_fn       s_next_phys_rep      = 0;
static phys_disp_fn       s_next_phys_alt      = 0;
static phys_disp_fn       s_next_phys_dial     = 0;
static egl_term_fn        s_next_egl_terminate = 0;
static egl_destroy_ctx_fn s_next_egl_destroy_ctx = 0;
static egl_swap_fn        s_next_egl_swap      = 0;
static osd_get_str_fn     s_next_osd_get_str   = 0;
static osd_get_char_fn    s_next_osd_get_char  = 0;
static ui_touch_msg_fn    s_next_ui_touch_msg  = 0;
static S5HookId           s_hk_ui_touch_msg    = S5_HOOK_INVALID_ID;
static uint8_t            s_touch_suppressed  = 0u;
static uint16_t           s_touch_down        = 0u;
static uint16_t           s_touch_cur         = 0u;
static uint32_t           s_touch_down_epoch  = 0u;
static int32_t            s_gauge_down_val    = 0;
static uint8_t            s_gauge_dragged     = 0u;
static volatile uint32_t  s_pending_touch     = 0u;

static S5HookId s_hk_online_manual   = S5_HOOK_INVALID_ID;
static S5HookId s_hk_soft_key        = S5_HOOK_INVALID_ID;
static S5HookId s_hk_ui_heartbeat    = S5_HOOK_INVALID_ID;
static S5HookId s_hk_phys_gate       = S5_HOOK_INVALID_ID;
static S5HookId s_hk_phys_main       = S5_HOOK_INVALID_ID;
static S5HookId s_hk_phys_rep        = S5_HOOK_INVALID_ID;
static S5HookId s_hk_phys_alt        = S5_HOOK_INVALID_ID;
static S5HookId s_hk_phys_dial       = S5_HOOK_INVALID_ID;
static S5HookId s_hk_egl_terminate   = S5_HOOK_INVALID_ID;
static S5HookId s_hk_egl_destroy_ctx = S5_HOOK_INVALID_ID;
static S5HookId s_hk_egl_swap        = S5_HOOK_INVALID_ID;
static S5HookId s_hk_osd_get_str     = S5_HOOK_INVALID_ID;
static S5HookId s_hk_osd_get_char    = S5_HOOK_INVALID_ID;

/* UTF-16LE dynamic menu label (ZERO 20_osdover.bin NAND modification; reverts to stock if SD removed!) */
static const uint16_t k_menu_title_luminol[8] = {
    'L','u','m','i','n','o','l', 0
};
#endif

/* ========================= SMALL FREESTANDING HELPERS ========================= */

static void ui_strcpy_lim(char *dst, const char *src, uint32_t max_len) {
    if (!dst || max_len == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    uint32_t i = 0u;
    while (i + 1u < max_len && src[i]) {
        dst[i] = src[i];
        i++;
    }
    /* Avoid splitting a multi-byte UTF-8 character when truncated */
    if (src[i] != '\0' && i > 0u) {
        while (i > 0u && (((uint8_t)dst[i - 1u] & 0xC0u) == 0x80u))
            i--;
        if (i > 0u && ((uint8_t)dst[i - 1u] >= 0xC0u))
            i--;
    }
    dst[i] = '\0';
}

static void ui_strcat_lim(char *dst, const char *src, uint32_t max_len) {
    if (!dst || !src || max_len == 0u) return;
    uint32_t len = 0u;
    while (len < max_len && dst[len]) len++;
    if (len >= max_len) return;
    ui_strcpy_lim(dst + len, src, max_len - len);
}

static void ui_fmt_int(char *dst, uint32_t max_len, int32_t val) {
    if (!dst || max_len < 2u) return;
    char tmp[16];
    uint32_t k = 0u;
    uint32_t pos = 0u;
    uint32_t u;
    if (val < 0) {
        dst[pos++] = '-';
        u = (uint32_t)(-(val + 1)) + 1u;
    } else {
        u = (uint32_t)val;
    }
    if (u == 0u) {
        tmp[k++] = '0';
    } else {
        while (u > 0u && k < 12u) {
            tmp[k++] = (char)('0' + (u % 10u));
            u /= 10u;
        }
    }
    while (k > 0u && pos + 1u < max_len)
        dst[pos++] = tmp[--k];
    dst[pos] = '\0';
}

static uint32_t ui_fnv1a(uint32_t h, const uint8_t *data, uint32_t len) {
    for (uint32_t i = 0u; i < len; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

static void ui_commit_now(int force) {
    if (!force) {
        uint32_t dt = g_ui_state.now_ms - s_last_commit_ms;
        if (s_last_commit_ms != 0u && dt < S5_UI_MIN_REFRESH_MS) {
            g_ui_state.dirty = 1u;
            return;
        }
    }
    g_ui_state.dirty = 0u;
    s_last_commit_ms = g_ui_state.now_ms;
    g_ui_state.total_commits++;
    s5_fw_commit_ui();
}

/* ========================= NAV & ITEM FILTERING ========================= */

static int ui_item_is_visible_slot(uint32_t idx) {
    if (idx >= S5_UI_MAX_ITEMS || !s_items[idx].used) return 0;
    if (s_items[idx].spec.is_visible)
        return s_items[idx].spec.is_visible(s_items[idx].spec.ctx) ? 1 : 0;
    return 1;
}

uint32_t s5_ui_collect_visible_items(S5UiHandle page, S5UiHandle *out_ids, uint32_t max_ids) {
    uint32_t n = 0u;
    if (page < 0 || (uint32_t)page >= S5_UI_MAX_PAGES || !s_pages[page].used)
        return 0u;
    for (uint32_t i = 0u; i < S5_UI_MAX_ITEMS && n < max_ids; ++i) {
        if (s_items[i].used && (S5UiHandle)s_items[i].page_id == page && ui_item_is_visible_slot(i)) {
            if (out_ids) out_ids[n] = (S5UiHandle)i;
            n++;
        }
    }
    return n;
}

static int ui_page_has_any_item(S5UiHandle page) {
    for (uint32_t i = 0u; i < S5_UI_MAX_ITEMS; ++i) {
        if (s_items[i].used && (S5UiHandle)s_items[i].page_id == page)
            return 1;
    }
    return 0;
}

static uint32_t ui_collect_l2_tabs(S5UiHandle l1_page, S5UiHandle *out_ids, uint32_t max_ids) {
    uint32_t n = 0u;
    if (l1_page < 0 || (uint32_t)l1_page >= S5_UI_MAX_PAGES || !s_pages[l1_page].used)
        return 0u;
    for (uint32_t p = 1u; p < S5_UI_MAX_PAGES && n < max_ids; ++p) {
        if (s_pages[p].used &&
            s_pages[p].level == S5_UI_PAGE_LEVEL_L2 &&
            s_pages[p].parent_page == (int8_t)l1_page) {
            if (out_ids) out_ids[n] = (S5UiHandle)p;
            n++;
        }
    }
    return n;
}

static uint32_t ui_collect_l1_tabs(S5UiHandle *out_ids, uint32_t max_ids) {
    uint32_t n = 0u;
    /* 1. Plugin-registered L1 tabs first (strict LIST.TXT order!) */
    for (uint32_t p = 1u; p < S5_UI_MAX_PAGES && n < max_ids; ++p) {
        if (!s_pages[p].used || s_pages[p].level != S5_UI_PAGE_LEVEL_L1)
            continue;
        if (s_pages[p].plugin_fourcc == S5_UI_FOURCC_SYS)
            continue;
        if (out_ids) out_ids[n] = (S5UiHandle)p;
        n++;
    }
    /* 2. Legacy S5_UI_PAGE_ROOT (slot 0, "插件功能") ONLY if plugins registered items/L2 under it */
    if (n < max_ids && s_pages[0].used && s_pages[0].level == S5_UI_PAGE_LEVEL_L1 &&
        (ui_page_has_any_item(0) || ui_collect_l2_tabs(0, 0, 1u) > 0u)) {
        if (out_ids) out_ids[n] = (S5UiHandle)0;
        n++;
    }
    /* 3. Built-in system L1 tabs ("全局设置") always last */
    for (uint32_t p = 1u; p < S5_UI_MAX_PAGES && n < max_ids; ++p) {
        if (!s_pages[p].used || s_pages[p].level != S5_UI_PAGE_LEVEL_L1)
            continue;
        if (s_pages[p].plugin_fourcc != S5_UI_FOURCC_SYS)
            continue;
        if (out_ids) out_ids[n] = (S5UiHandle)p;
        n++;
    }
    return n;
}

uint32_t s5_ui_get_rows_per_page(void) {
    return (s_ui_theme == S5_UI_THEME_S5_SUBPAGE) ? S5_UI_SUBPAGE_ROWS : S5_UI_ROWS_PER_PAGE;
}

static uint32_t ui_rail_rows_max(void) {
    return (s_ui_theme == S5_UI_THEME_S5_SUBPAGE) ? S5_UI_SUBPAGE_ROWS : S5_UI_RAIL_ROWS_MAX;
}

static void ui_clamp_rail_scroll(uint8_t sel, uint32_t count, uint8_t *io_scroll) {
    uint32_t max_rows = ui_rail_rows_max();
    if (count <= max_rows) {
        *io_scroll = 0u;
        return;
    }
    /* In S5 Sub-Page mode, L1/L2 is a full-screen paginated list with [1] [2] page tabs:
     * snap scroll strictly to page boundaries (0, 6, 12...) just like stock Panasonic S5D. */
    if (s_ui_theme == S5_UI_THEME_S5_SUBPAGE) {
        *io_scroll = (uint8_t)(((uint32_t)sel / max_rows) * max_rows);
        return;
    }
    if (sel < *io_scroll)
        *io_scroll = sel;
    if (sel >= *io_scroll + max_rows)
        *io_scroll = (uint8_t)(sel - max_rows + 1u);
    if ((uint32_t)*io_scroll + max_rows > count)
        *io_scroll = (uint8_t)(count - max_rows);
}

static void ui_clamp_nav_top(void) {
    if (g_ui_state.nav_depth == 0u) {
        g_ui_state.nav_depth = 1u;
        s_nav[0].page = S5_UI_PAGE_ROOT;
        s_nav[0].cursor = 0u;
        s_nav[0].scroll_top = 0u;
    }
    S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
    uint32_t count = s5_ui_collect_visible_items(top->page, 0, S5_UI_MAX_ITEMS);
    uint32_t rpp = s5_ui_get_rows_per_page();
    if (count == 0u) {
        top->cursor = 0u;
        top->scroll_top = 0u;
        return;
    }
    if (top->cursor >= count)
        top->cursor = count - 1u;
    /* True page-based pagination (0, rpp, 2*rpp...) matching stock Panasonic S5D [1] [2] tabs. */
    top->scroll_top = (count <= rpp) ? 0u : ((top->cursor / rpp) * rpp);
}

static void ui_sync_active_content_page(int reset_list_cursor) {
    S5UiHandle l1_ids[S5_UI_MAX_PAGES];
    S5UiHandle l2_ids[S5_UI_MAX_PAGES];
    uint32_t l1_cnt = ui_collect_l1_tabs(l1_ids, S5_UI_MAX_PAGES);
    if (l1_cnt == 0u) {
        s_l1_sel = 0u; s_l1_scroll = 0u;
        s_l2_sel = 0u; s_l2_scroll = 0u;
        s_nav[0].page = S5_UI_PAGE_ROOT;
        if (reset_list_cursor) {
            g_ui_state.nav_depth = 1u;
            s_nav[0].cursor = 0u;
            s_nav[0].scroll_top = 0u;
        }
        ui_clamp_nav_top();
        return;
    }

    if (s_l1_sel >= l1_cnt) s_l1_sel = (uint8_t)(l1_cnt - 1u);
    ui_clamp_rail_scroll(s_l1_sel, l1_cnt, &s_l1_scroll);
    S5UiHandle active_l1 = l1_ids[s_l1_sel];

    uint32_t l2_cnt = ui_collect_l2_tabs(active_l1, l2_ids, S5_UI_MAX_PAGES);
    S5UiHandle content_page = active_l1;
    if (l2_cnt > 0u) {
        if (s_l2_sel >= l2_cnt) s_l2_sel = (uint8_t)(l2_cnt - 1u);
        ui_clamp_rail_scroll(s_l2_sel, l2_cnt, &s_l2_scroll);
        content_page = l2_ids[s_l2_sel];
    } else {
        s_l2_sel = 0u;
        s_l2_scroll = 0u;
        if (s_focus_zone == S5_UI_FOCUS_L2)
            s_focus_zone = S5_UI_FOCUS_L1;
    }

    s_nav[0].page = content_page;
    if (reset_list_cursor) {
        g_ui_state.nav_depth = 1u;
        s_nav[0].cursor = 0u;
        s_nav[0].scroll_top = 0u;
    }
    ui_clamp_nav_top();
    s5_dmb_sy();
}

/* ========================= VALUE FORMATTING & HASHING ========================= */

static uint32_t ui_eff_enum_count(const S5UiItemSpec *sp) {
    if (!sp || !sp->enum_labels || sp->enum_count == 0u) return 0u;
    uint32_t n = 0u;
    while (n < sp->enum_count && sp->enum_labels[n] != 0)
        n++;
    return n;
}

void s5_ui_format_item_value(S5UiHandle item, char *buf, uint32_t max_len, int *out_is_active) {
    if (out_is_active) *out_is_active = 0;
    if (!buf || max_len == 0u) return;
    buf[0] = '\0';
    if (item < 0 || (uint32_t)item >= S5_UI_MAX_ITEMS || !s_items[item].used) return;

    const S5UiItemSpec *sp = &s_items[item].spec;
    int32_t val = sp->get_val ? sp->get_val(sp->ctx) : 0;

    if (sp->format_val) {
        sp->format_val(sp->ctx, buf, max_len);
        if (out_is_active && (sp->flags & S5_UI_FLAG_HIGHLIGHT_ON) && val != 0)
            *out_is_active = 1;
        return;
    }

    switch (sp->kind) {
    case S5_UI_TOGGLE:
        ui_strcpy_lim(buf, val ? "ON" : "OFF", max_len);
        if (out_is_active && val != 0 && (sp->flags & S5_UI_FLAG_HIGHLIGHT_ON))
            *out_is_active = 1;
        break;
    case S5_UI_ENUM: {
        uint32_t cnt = ui_eff_enum_count(sp);
        if (cnt > 0u) {
            uint32_t idx = (val >= 0 && (uint32_t)val < cnt) ? (uint32_t)val : 0u;
            ui_strcpy_lim(buf, sp->enum_labels[idx] ? sp->enum_labels[idx] : "", max_len);
            if (out_is_active && idx != 0u && (sp->flags & S5_UI_FLAG_HIGHLIGHT_ON))
                *out_is_active = 1;
        }
        break;
    }
    case S5_UI_INT:
        ui_fmt_int(buf, max_len, val);
        if (sp->int_unit && sp->int_unit[0]) {
            ui_strcat_lim(buf, " ", max_len);
            ui_strcat_lim(buf, sp->int_unit, max_len);
        }
        if (out_is_active && val != 0 && (sp->flags & S5_UI_FLAG_HIGHLIGHT_ON))
            *out_is_active = 1;
        break;
    case S5_UI_ACTION:
        ui_strcpy_lim(buf, "Run", max_len);
        break;
    case S5_UI_SUBPAGE:
        buf[0] = '\0';
        break;
    case S5_UI_INFO:
        ui_fmt_int(buf, max_len, val);
        break;
    default:
        break;
    }
}

void s5_ui_format_int_value(S5UiHandle item, int32_t val, char *buf, uint32_t max_len) {
    if (!buf || max_len == 0u) return;
    buf[0] = '\0';
    if (item < 0 || (uint32_t)item >= S5_UI_MAX_ITEMS || !s_items[item].used) return;
    const S5UiItemSpec *sp = &s_items[item].spec;
    if (sp->format_val) {
        sp->format_val(sp->ctx, buf, max_len);
        return;
    }
    ui_fmt_int(buf, max_len, val);
    if (sp->int_unit && sp->int_unit[0]) {
        ui_strcat_lim(buf, " ", max_len);
        ui_strcat_lim(buf, sp->int_unit, max_len);
    }
}

static uint32_t ui_compute_item_hash(S5UiHandle item) {
    char vbuf[S5_UI_VAL_TEXT_MAX];
    int active = 0;
    s5_ui_format_item_value(item, vbuf, sizeof(vbuf), &active);
    uint32_t h = 2166136261u;
    uint32_t len = 0u;
    while (vbuf[len]) len++;
    h = ui_fnv1a(h, (const uint8_t *)vbuf, len);
    uint8_t act_b = (uint8_t)active;
    h = ui_fnv1a(h, &act_b, 1u);
    return h;
}

/* ========================= PUBLIC REGISTRATION API ========================= */

void s5_ui_set_loading_owner(int32_t owner_slot) {
    s_loading_owner = owner_slot;
}

void s5_ui_rollback_owner(int32_t owner_slot) {
    if (owner_slot < 0) return;
    if (g_ui_state.dialog_open)
        s5_ui_close_dialog();
    s_drawer.active = 0u;
    for (uint32_t i = 0u; i < S5_UI_MAX_ITEMS; ++i) {
        if (s_items[i].used && s_items[i].owner_slot == (int8_t)owner_slot) {
            s_items[i].used = 0u;
            if (g_ui_state.item_count > 0u) g_ui_state.item_count--;
        }
    }
    for (uint32_t p = 1u; p < S5_UI_MAX_PAGES; ++p) {
        if (s_pages[p].used && s_pages[p].owner_slot == (int8_t)owner_slot) {
            s_pages[p].used = 0u;
            if (g_ui_state.page_count > 0u) g_ui_state.page_count--;
        }
    }
    for (uint32_t h = 0u; h < S5_UI_MAX_HUDS; ++h) {
        if (s_huds[h].used && s_huds[h].owner_slot == (int8_t)owner_slot) {
            s_huds[h].used = 0u;
            s_huds[h].visible = 0u;
            if (g_ui_state.hud_count > 0u) g_ui_state.hud_count--;
        }
    }
    /* Ensure nav stack never references a removed plugin page */
    int nav_broken = 0;
    for (uint32_t d = 0u; d < g_ui_state.nav_depth && d < S5_UI_NAV_DEPTH; ++d) {
        S5UiHandle pg = s_nav[d].page;
        if (pg < 0 || (uint32_t)pg >= S5_UI_MAX_PAGES || !s_pages[pg].used) {
            nav_broken = 1;
            break;
        }
    }
    if (nav_broken) {
        g_ui_state.nav_depth = 1u;
        s_nav[0].page = S5_UI_PAGE_ROOT;
        s_nav[0].cursor = 0u;
        s_nav[0].scroll_top = 0u;
        s_l1_sel = 0u;
        s_l2_sel = 0u;
        s_focus_zone = S5_UI_FOCUS_L1;
    }
    ui_clamp_nav_top();
    s5_dmb_sy();
}

static S5UiHandle ui_alloc_page_slot(const char *title, uint32_t plugin_fourcc, int8_t parent_page, uint8_t level) {
    if (!title || !title[0]) return S5_UI_INVALID_HANDLE;
    for (uint32_t p = 1u; p < S5_UI_MAX_PAGES; ++p) {
        if (!s_pages[p].used) {
            s_pages[p].used = 1u;
            s_pages[p].owner_slot = (int8_t)s_loading_owner;
            s_pages[p].parent_page = parent_page;
            s_pages[p].level = level;
            s_pages[p].plugin_fourcc = plugin_fourcc;
            s_pages[p].title = title;
            g_ui_state.page_count++;
            return (S5UiHandle)p;
        }
    }
    return S5_UI_INVALID_HANDLE;
}

S5UiHandle s5_ui_add_l1_tab(const char *title, uint32_t plugin_fourcc) {
    return ui_alloc_page_slot(title, plugin_fourcc, -1, S5_UI_PAGE_LEVEL_L1);
}

S5UiHandle s5_ui_add_l2_tab(S5UiHandle l1_tab, const char *title) {
    if (l1_tab < 0 || (uint32_t)l1_tab >= S5_UI_MAX_PAGES || !s_pages[l1_tab].used)
        return S5_UI_INVALID_HANDLE;
    if (s_pages[l1_tab].level != S5_UI_PAGE_LEVEL_L1)
        return S5_UI_INVALID_HANDLE;
    return ui_alloc_page_slot(title, s_pages[l1_tab].plugin_fourcc, (int8_t)l1_tab, S5_UI_PAGE_LEVEL_L2);
}

S5UiHandle s5_ui_create_page(const char *title, uint32_t plugin_fourcc) {
    return ui_alloc_page_slot(title, plugin_fourcc, -1, S5_UI_PAGE_LEVEL_SUBPAGE);
}

S5UiHandle s5_ui_register_item(S5UiHandle page, const S5UiItemSpec *spec) {
    if (!spec || !spec->label) return S5_UI_INVALID_HANDLE;
    if (page < 0 || (uint32_t)page >= S5_UI_MAX_PAGES || !s_pages[page].used)
        return S5_UI_INVALID_HANDLE;
    if (spec->kind > S5_UI_INFO) return S5_UI_INVALID_HANDLE;
    if (spec->kind == S5_UI_SUBPAGE) {
        if (spec->target_page <= 0 || (uint32_t)spec->target_page >= S5_UI_MAX_PAGES || !s_pages[spec->target_page].used)
            return S5_UI_INVALID_HANDLE;
    }

    for (uint32_t i = 0u; i < S5_UI_MAX_ITEMS; ++i) {
        if (!s_items[i].used) {
            s_items[i].used = 1u;
            s_items[i].owner_slot = (int8_t)s_loading_owner;
            s_items[i].page_id = (uint8_t)page;
            s_items[i].last_check_ms = 0u;
            s_items[i].last_hash = 0u;
            s_items[i].has_hash = 0u;
            s_items[i].spec = *spec;
            g_ui_state.item_count++;
            return (S5UiHandle)i;
        }
    }
    return S5_UI_INVALID_HANDLE;
}

int s5_ui_unregister_item(S5UiHandle item) {
    if (item < 0 || (uint32_t)item >= S5_UI_MAX_ITEMS || !s_items[item].used)
        return -1;
    s_items[item].used = 0u;
    if (g_ui_state.item_count > 0u) g_ui_state.item_count--;
    ui_clamp_nav_top();
    if (g_ui_state.visible)
        s5_ui_invalidate();
    return 0;
}

S5UiHandle s5_ui_register_hud(const S5UiHudSpec *spec) {
    if (!spec || !spec->on_render) return S5_UI_INVALID_HANDLE;
    for (uint32_t h = 0u; h < S5_UI_MAX_HUDS; ++h) {
        if (!s_huds[h].used) {
            s_huds[h].used = 1u;
            s_huds[h].owner_slot = (int8_t)s_loading_owner;
            s_huds[h].visible = 0u;
            s_huds[h].last_check_ms = 0u;
            s_huds[h].spec = *spec;
            g_ui_state.hud_count++;
            return (S5UiHandle)h;
        }
    }
    return S5_UI_INVALID_HANDLE;
}

int s5_ui_set_hud_visible(S5UiHandle hud, int visible) {
    if (hud < 0 || (uint32_t)hud >= S5_UI_MAX_HUDS || !s_huds[hud].used)
        return -1;
    s_huds[hud].visible = visible ? 1u : 0u;
    ui_commit_now(1);
    return 0;
}

void s5_ui_invalidate(void) {
    if (!g_ui_state.visible && !g_ui_state.dialog_open && !s5_ui_has_active_huds())
        return;
    ui_commit_now(0);
}

void s5_ui_mark_cfg_dirty(void) {
    g_ui_state.cfg_status = S5_UI_CFG_DIRTY;
}

static void ui_sync_clock_ms(uint32_t fallback_dt_ms) {
#ifndef S5_HOST_TEST
    uint32_t hw = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
    if (hw != 0u) {
        if (!s_hw_ms_init) {
            s_last_hw_ms = hw;
            s_last_hb_ms = hw;
            s_hw_ms_init = 1u;
            g_ui_state.now_ms += fallback_dt_ms;
        } else {
            uint32_t dt = hw - s_last_hw_ms;
            s_last_hw_ms = hw;
            g_ui_state.now_ms += dt;
        }
        return;
    }
#endif
    g_ui_state.now_ms += fallback_dt_ms;
}

void s5_ui_toast(const char *utf8_msg, uint16_t duration_ms) {
    if (!utf8_msg || !utf8_msg[0]) {
        s_toast_msg[0] = '\0';
        s_toast_expire_ms = 0u;
        s_touch_epoch++;
        return;
    }
    ui_sync_clock_ms(0u);
    ui_strcpy_lim(s_toast_msg, utf8_msg, sizeof(s_toast_msg));
    uint32_t dur = (duration_ms < 200u) ? 200u : (uint32_t)duration_ms;
    s_toast_expire_ms = g_ui_state.now_ms + dur;
    if (s_toast_expire_ms == 0u) s_toast_expire_ms = 1u;
    s_touch_epoch++;
    if (g_ui_state.visible || g_ui_state.dialog_open || s5_ui_has_active_huds())
        ui_commit_now(1);
}

int s5_ui_show_dialog(const S5UiDialogSpec *spec) {
    if (!spec) return -1;
    uint8_t *p = (uint8_t *)&s_dialog;
    for (uint32_t i = 0u; i < sizeof(s_dialog); ++i) p[i] = 0u;

    ui_strcpy_lim(s_dialog.title, (spec->title && spec->title[0]) ? spec->title : "Notice", sizeof(s_dialog.title));
    ui_strcpy_lim(s_dialog.message, spec->message ? spec->message : "", sizeof(s_dialog.message));

    if (spec->btn_right && spec->btn_right[0]) {
        s_dialog.btn_count = 2u;
        ui_strcpy_lim(s_dialog.btn_labels[0],
                      (spec->btn_left && spec->btn_left[0]) ? spec->btn_left : "Cancel",
                      sizeof(s_dialog.btn_labels[0]));
        ui_strcpy_lim(s_dialog.btn_labels[1], spec->btn_right, sizeof(s_dialog.btn_labels[1]));
        s_dialog.focus_btn = (spec->default_btn != 0u) ? 1u : 0u;
    } else {
        s_dialog.btn_count = 1u;
        ui_strcpy_lim(s_dialog.btn_labels[0],
                      (spec->btn_left && spec->btn_left[0]) ? spec->btn_left : "OK",
                      sizeof(s_dialog.btn_labels[0]));
        s_dialog.focus_btn = 0u;
    }

    s_dialog.active = 1u;
    s_dialog_ctx = spec->ctx;
    s_dialog_cb  = spec->on_result;
    g_ui_state.dialog_open = 1u;
    s_touch_epoch++;
    ui_commit_now(1);
    return 0;
}

void s5_ui_close_dialog(void) {
    if (!s_dialog.active && !g_ui_state.dialog_open) return;
    s_dialog.active = 0u;
    s_dialog_ctx = 0;
    s_dialog_cb = 0;
    g_ui_state.dialog_open = 0u;
    s_touch_epoch++;
    ui_commit_now(1);
}

uint32_t s5_ui_get_touch_epoch(void) {
    return s_touch_epoch;
}

int s5_ui_is_dialog_open(void) {
    return (s_dialog.active || g_ui_state.dialog_open) ? 1 : 0;
}

int s5_ui_is_open(void) {
    return g_ui_state.visible ? 1 : 0;
}

void s5_ui_open(S5UiHandle page) {
    S5UiHandle l1_ids[S5_UI_MAX_PAGES];
    S5UiHandle l2_ids[S5_UI_MAX_PAGES];
    uint32_t l1_cnt = ui_collect_l1_tabs(l1_ids, S5_UI_MAX_PAGES);

    s_drawer.active = 0u;
    s_help.active   = 0u;
    s_disp_sticky   = 0u;
    s_l1_sel = 0u; s_l1_scroll = 0u;
    s_l2_sel = 0u; s_l2_scroll = 0u;
    g_ui_state.nav_depth = 1u;

    if (page > 0 && (uint32_t)page < S5_UI_MAX_PAGES && s_pages[page].used) {
        if (s_pages[page].level == S5_UI_PAGE_LEVEL_L1) {
            for (uint32_t i = 0u; i < l1_cnt; ++i) {
                if (l1_ids[i] == page) { s_l1_sel = (uint8_t)i; break; }
            }
        } else if (s_pages[page].level == S5_UI_PAGE_LEVEL_L2) {
            S5UiHandle parent = (S5UiHandle)s_pages[page].parent_page;
            for (uint32_t i = 0u; i < l1_cnt; ++i) {
                if (l1_ids[i] == parent) { s_l1_sel = (uint8_t)i; break; }
            }
            uint32_t l2_cnt = ui_collect_l2_tabs(parent, l2_ids, S5_UI_MAX_PAGES);
            for (uint32_t j = 0u; j < l2_cnt; ++j) {
                if (l2_ids[j] == page) { s_l2_sel = (uint8_t)j; break; }
            }
        }
    }

    ui_sync_active_content_page(1);
    if (page > 0 && (uint32_t)page < S5_UI_MAX_PAGES && s_pages[page].used &&
        s_pages[page].level == S5_UI_PAGE_LEVEL_SUBPAGE) {
        g_ui_state.nav_depth = 2u;
        s_nav[1].page = page;
        s_nav[1].cursor = 0u;
        s_nav[1].scroll_top = 0u;
        ui_clamp_nav_top();
    }

    if (s_ui_theme == S5_UI_THEME_S5_SUBPAGE && page == S5_UI_PAGE_ROOT) {
        /* Authentic Power Save Mode root: start at Luminol module list (L1 rows) */
        s_focus_zone = S5_UI_FOCUS_L1;
    } else if (s_ui_theme == S5_UI_THEME_S5_SUBPAGE && page > 0 &&
               (uint32_t)page < S5_UI_MAX_PAGES && s_pages[page].used &&
               s_pages[page].level == S5_UI_PAGE_LEVEL_L1 &&
               ui_collect_l2_tabs(page, 0, 1u) > 0u) {
        s_focus_zone = S5_UI_FOCUS_L2;
    } else {
        uint32_t item_cnt = s5_ui_collect_visible_items(s_nav[g_ui_state.nav_depth - 1u].page, 0, S5_UI_MAX_ITEMS);
        if (item_cnt > 0u) {
            s_focus_zone = S5_UI_FOCUS_LIST;
        } else if (l1_cnt > 0u && ui_collect_l2_tabs(l1_ids[s_l1_sel], 0, 1u) > 0u) {
            s_focus_zone = S5_UI_FOCUS_L2;
        } else {
            s_focus_zone = S5_UI_FOCUS_L1;
        }
    }

    g_ui_state.open_count++;
    g_ui_state.visible = 1u;
    g_ui_diag.captured = 0u;
    s_touch_epoch++;
    s5_ui_diag_event("OPEN", (uint32_t)page, g_ui_state.gpu_ready, g_ui_state.egl_epoch);
#ifndef S5_HOST_TEST
    s5_ui_ensure_cjk_font();
#endif
    ui_commit_now(1);
}

static void ui_cancel_drawer(void) {
    if (!s_drawer.active) return;
    s_drawer.active = 0u;
    if (s_drawer.kind == S5_UI_DRAWER_INT) {
        const S5UiItemSpec *sp = s5_ui_get_item_spec(s_drawer.item);
        if (sp && sp->set_val) sp->set_val(sp->ctx, s_drawer.orig_val);
    }
}

void s5_ui_close(int save_cfg) {
#ifndef S5_HOST_TEST
    s_touch_down = 0u;
    s_touch_cur = 0u;
    (void)__sync_lock_test_and_set(&s_pending_touch, 0u);
#endif
    s_touch_epoch++;
    s_dialog.active = 0u;
    s_dialog_ctx = 0;
    s_dialog_cb = 0;
    ui_cancel_drawer();
    s_help.active   = 0u;
    s_disp_sticky   = 0u;
    s_toast_msg[0]  = '\0';
    s_toast_expire_ms = 0u;
    g_ui_state.dialog_open = 0u;
    if (save_cfg && (g_ui_state.cfg_status == S5_UI_CFG_DIRTY || g_kv_state.dirty != 0u))
        (void)s5_ui_cfg_save();
    g_ui_state.visible = 0u;
    s5_ui_diag_event("CLOS", (uint32_t)save_cfg, g_ui_state.render_count, g_ui_state.vg_err_cnt);
#ifndef S5_HOST_TEST
    s5_ui_flush_diag_log();
#endif
    ui_commit_now(1);
}

/* ========================= INTERACTION & NAVIGATION ========================= */

static void ui_clamp_drawer_scroll(void) {
    if (s_drawer.count <= S5_UI_SUBPAGE_ROWS) {
        s_drawer.scroll = 0u;
        return;
    }
    if (s_drawer.sel < s_drawer.scroll)
        s_drawer.scroll = s_drawer.sel;
    if (s_drawer.sel >= s_drawer.scroll + S5_UI_SUBPAGE_ROWS)
        s_drawer.scroll = (uint8_t)(s_drawer.sel - S5_UI_SUBPAGE_ROWS + 1u);
    if ((uint32_t)s_drawer.scroll + S5_UI_SUBPAGE_ROWS > s_drawer.count)
        s_drawer.scroll = (uint8_t)(s_drawer.count - S5_UI_SUBPAGE_ROWS);
}

static int ui_open_drawer(S5UiHandle item) {
    if (item < 0 || (uint32_t)item >= S5_UI_MAX_ITEMS || !s_items[item].used) return 0;
    const S5UiItemSpec *sp = &s_items[item].spec;
    if (sp->flags & S5_UI_FLAG_DISABLED) return 0;

    uint8_t *dp = (uint8_t *)&s_drawer;
    for (uint32_t i = 0u; i < sizeof(s_drawer); ++i) dp[i] = 0u;

    int32_t cur = sp->get_val ? sp->get_val(sp->ctx) : 0;
    if (sp->kind == S5_UI_TOGGLE) {
        s_drawer.active   = 1u;
        s_drawer.kind     = S5_UI_DRAWER_TOGGLE;
        s_drawer.count    = 2u;
        s_drawer.item     = item;
        s_drawer.orig_val = cur ? 1 : 0;
        s_drawer.sel      = (s_drawer.orig_val != 0) ? 0u : 1u; /* Row 0 = 开启 (1), Row 1 = 关闭 (0) */
        s_drawer.scroll   = 0u;
        return 1;
    }
    if (sp->kind == S5_UI_ENUM) {
        uint32_t cnt = ui_eff_enum_count(sp);
        if (cnt == 0u) return 0;
        s_drawer.active   = 1u;
        s_drawer.kind     = S5_UI_DRAWER_ENUM;
        s_drawer.count    = (uint8_t)cnt;
        s_drawer.item     = item;
        s_drawer.orig_val = cur;
        s_drawer.sel      = (cur >= 0 && (uint32_t)cur < cnt) ? (uint8_t)cur : 0u;
        ui_clamp_drawer_scroll();
        return 1;
    }
    if (sp->kind == S5_UI_INT) {
        s_drawer.active   = 1u;
        s_drawer.kind     = S5_UI_DRAWER_INT;
        s_drawer.count    = 0u;
        s_drawer.item     = item;
        s_drawer.orig_val = cur;
        s_drawer.cur_val  = cur;
        return 1;
    }
    return 0;
}

static void ui_handle_drawer_key(uint32_t key) {
    if (!s_drawer.active) return;
    if (s_drawer.item < 0 || (uint32_t)s_drawer.item >= S5_UI_MAX_ITEMS || !s_items[s_drawer.item].used) {
        s_drawer.active = 0u;
        return;
    }
    S5UiItemSpec *sp = &s_items[s_drawer.item].spec;

    if (s_drawer.kind == S5_UI_DRAWER_TOGGLE || s_drawer.kind == S5_UI_DRAWER_ENUM) {
        if ((key == S5_UI_KEY_UP || key == S5_UI_KEY_DIAL_L) && s_drawer.count > 0u) {
            s_drawer.sel = (s_drawer.sel == 0u) ? (uint8_t)(s_drawer.count - 1u) : (uint8_t)(s_drawer.sel - 1u);
            ui_clamp_drawer_scroll();
        } else if ((key == S5_UI_KEY_DOWN || key == S5_UI_KEY_DIAL_R) && s_drawer.count > 0u) {
            s_drawer.sel = (uint8_t)((s_drawer.sel + 1u >= s_drawer.count) ? 0u : (s_drawer.sel + 1u));
            ui_clamp_drawer_scroll();
        } else if (key == S5_UI_KEY_SET || key == S5_UI_KEY_CENTER) {
            int32_t nv = (s_drawer.kind == S5_UI_DRAWER_TOGGLE)
                ? ((s_drawer.sel == 0u) ? 1 : 0)
                : (int32_t)s_drawer.sel;
            s_drawer.active = 0u;
            if (sp->set_val) sp->set_val(sp->ctx, nv);
            if (sp->flags & S5_UI_FLAG_PERSIST) g_ui_state.cfg_status = S5_UI_CFG_DIRTY;
        } else if (key == S5_UI_KEY_LEFT || key == S5_UI_KEY_Q_MENU || key == S5_UI_KEY_PLAY) {
            ui_cancel_drawer();
        }
        return;
    }

    if (s_drawer.kind == S5_UI_DRAWER_INT) {
        int32_t step = (sp->int_step > 0) ? (int32_t)sp->int_step : 1;
        int32_t fstep = (sp->int_fast_step > 0) ? (int32_t)sp->int_fast_step : 10;
        if (key == S5_UI_KEY_UP || key == S5_UI_KEY_DIAL_R) {
            int32_t nv = s_drawer.cur_val + step;
            if (nv > (int32_t)sp->int_max) nv = (int32_t)sp->int_max;
            s_drawer.cur_val = nv;
            if (sp->set_val) sp->set_val(sp->ctx, nv);
        } else if (key == S5_UI_KEY_DOWN || key == S5_UI_KEY_DIAL_L) {
            int32_t nv = s_drawer.cur_val - step;
            if (nv < (int32_t)sp->int_min) nv = (int32_t)sp->int_min;
            s_drawer.cur_val = nv;
            if (sp->set_val) sp->set_val(sp->ctx, nv);
        } else if (key == S5_UI_KEY_RIGHT) {
            int32_t nv = s_drawer.cur_val + fstep;
            if (s_drawer.cur_val >= (int32_t)sp->int_max) nv = (int32_t)sp->int_min;
            else if (nv > (int32_t)sp->int_max) nv = (int32_t)sp->int_max;
            s_drawer.cur_val = nv;
            if (sp->set_val) sp->set_val(sp->ctx, nv);
        } else if (key == S5_UI_KEY_SET || key == S5_UI_KEY_CENTER) {
            if (sp->set_val) sp->set_val(sp->ctx, s_drawer.cur_val);
            if (sp->flags & S5_UI_FLAG_PERSIST) g_ui_state.cfg_status = S5_UI_CFG_DIRTY;
            s_drawer.active = 0u;
        } else if (key == S5_UI_KEY_LEFT || key == S5_UI_KEY_Q_MENU || key == S5_UI_KEY_PLAY) {
            ui_cancel_drawer();
        }
    }
}

static void ui_adjust_item(S5UiHandle item, int dir, int is_set) {
    if (item < 0 || (uint32_t)item >= S5_UI_MAX_ITEMS) return;
    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 1u);
    s5_dmb_sy();
    if (!s_items[item].used) {
        s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
        return;
    }
    S5UiItemSpec *sp = &s_items[item].spec;
    if (sp->flags & S5_UI_FLAG_DISABLED) {
        s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
        return;
    }

    switch (sp->kind) {
    case S5_UI_TOGGLE: {
        int32_t cur = sp->get_val ? sp->get_val(sp->ctx) : 0;
        int32_t nv = cur ? 0 : 1;
        if (sp->set_val) sp->set_val(sp->ctx, nv);
        if (sp->flags & S5_UI_FLAG_PERSIST) g_ui_state.cfg_status = S5_UI_CFG_DIRTY;
        break;
    }
    case S5_UI_ENUM: {
        int32_t cnt = (int32_t)ui_eff_enum_count(sp);
        if (cnt == 0) break;
        int32_t cur = sp->get_val ? sp->get_val(sp->ctx) : 0;
        int32_t nv = cur + ((dir < 0) ? -1 : 1);
        if (nv < 0) nv = cnt - 1;
        if (nv >= cnt) nv = 0;
        if (sp->set_val) sp->set_val(sp->ctx, nv);
        if (sp->flags & S5_UI_FLAG_PERSIST) g_ui_state.cfg_status = S5_UI_CFG_DIRTY;
        break;
    }
    case S5_UI_INT: {
        if (is_set && sp->on_action) {
            sp->on_action(sp->ctx);
            break;
        }
        int32_t cur = sp->get_val ? sp->get_val(sp->ctx) : (int32_t)sp->int_min;
        int32_t step = is_set
            ? ((sp->int_fast_step > 0) ? (int32_t)sp->int_fast_step : 10)
            : ((sp->int_step > 0) ? (int32_t)sp->int_step : 1);
        int32_t nv = cur + ((dir < 0) ? -step : step);
        if (is_set && dir > 0 && cur >= (int32_t)sp->int_max)
            nv = (int32_t)sp->int_min;
        else if (nv < (int32_t)sp->int_min)
            nv = (int32_t)sp->int_min;
        else if (nv > (int32_t)sp->int_max)
            nv = (int32_t)sp->int_max;
        if (sp->set_val) sp->set_val(sp->ctx, nv);
        if (sp->flags & S5_UI_FLAG_PERSIST) g_ui_state.cfg_status = S5_UI_CFG_DIRTY;
        break;
    }
    case S5_UI_ACTION:
        if (is_set && sp->on_action)
            sp->on_action(sp->ctx);
        break;
    case S5_UI_SUBPAGE:
        if ((is_set || dir > 0) && g_ui_state.nav_depth < S5_UI_NAV_DEPTH) {
            S5UiNavFrame *nf = &s_nav[g_ui_state.nav_depth++];
            nf->page = sp->target_page;
            nf->cursor = 0u;
            nf->scroll_top = 0u;
            ui_clamp_nav_top();
        }
        break;
    case S5_UI_INFO:
    default:
        break;
    }
    s5_dmb_sy();
    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
}

void s5_ui_reset_defaults(void) {
    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 1u);
    s5_dmb_sy();
    s_drawer.active = 0u;
    s_help.active   = 0u;
    for (uint32_t i = 0u; i < S5_UI_MAX_ITEMS; ++i) {
        if (!s_items[i].used || !s_items[i].spec.set_val) continue;
        S5UiItemSpec *sp = &s_items[i].spec;
        if (!(sp->flags & S5_UI_FLAG_PERSIST)) continue;
        if (sp->kind == S5_UI_TOGGLE || sp->kind == S5_UI_ENUM)
            sp->set_val(sp->ctx, 0);
        else if (sp->kind == S5_UI_INT)
            sp->set_val(sp->ctx, (int32_t)sp->int_min);
    }
    s5_dmb_sy();
    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
    s5_key_reset_defaults();
    g_ui_state.cfg_status = S5_UI_CFG_DIRTY;
    s5_ui_toast("Defaults restored", 1200u);
}

static int ui_str_eq_lit(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static int ui_resolve_current_help(const char **out_title, const char **out_body, uint8_t *out_row) {
    const char *title = 0;
    const char *body  = 0;
    uint8_t row = 0u;

    if (s_drawer.active) {
        const S5UiItemSpec *sp = s5_ui_get_item_spec(s_drawer.item);
        row = 0xFFu;
        if (sp && sp->help && sp->help[0]) {
            title = sp->label ? sp->label : "Info";
            body  = sp->help;
        }
    } else if (s_focus_zone == S5_UI_FOCUS_L1 || s_focus_zone == S5_UI_FOCUS_L2) {
        S5UiHandle ids[S5_UI_MAX_PAGES];
        S5UiHandle pg = S5_UI_INVALID_HANDLE;
        if (s_focus_zone == S5_UI_FOCUS_L1) {
            uint32_t cnt = ui_collect_l1_tabs(ids, S5_UI_MAX_PAGES);
            if (cnt > 0u && s_l1_sel < cnt) {
                pg = ids[s_l1_sel];
                row = (s_l1_sel >= s_l1_scroll) ? (uint8_t)(s_l1_sel - s_l1_scroll) : 0u;
            }
        } else {
            uint32_t l1_cnt = ui_collect_l1_tabs(ids, S5_UI_MAX_PAGES);
            if (l1_cnt > 0u && s_l1_sel < l1_cnt) {
                S5UiHandle l2_ids[S5_UI_MAX_PAGES];
                uint32_t l2_cnt = ui_collect_l2_tabs(ids[s_l1_sel], l2_ids, S5_UI_MAX_PAGES);
                if (l2_cnt > 0u && s_l2_sel < l2_cnt) {
                    pg = l2_ids[s_l2_sel];
                    row = (s_l2_sel >= s_l2_scroll) ? (uint8_t)(s_l2_sel - s_l2_scroll) : 0u;
                }
            }
        }
        if (pg >= 0 && (uint32_t)pg < S5_UI_MAX_PAGES && s_pages[pg].used) {
            const char *pt = s_pages[pg].title ? s_pages[pg].title : "";
            title = pt;
            if (ui_str_eq_lit(pt, "Real-Time LUT") || ui_str_eq_lit(pt, "LUT")) {
                body = "Apply .s5l 3D LUTs to\nJPEG photos with Bayer\ndither & Live View sync.";
            } else if (ui_str_eq_lit(pt, "Date Stamp & Perf")) {
                body = "Imprint retro date stamps\non JPEG photos and set\n3-Core SMP acceleration.";
            } else if (ui_str_eq_lit(pt, "Video Unlock") || ui_str_eq_lit(pt, "视频解锁")) {
                body = "Remove 30-min rec limit\nand unlock Open Gate /\n400M ALL-I in RAM.";
            } else if (ui_str_eq_lit(pt, "按键映射")) {
                body = "Bind custom shortcuts to\nphysical camera buttons\nor test key codes live.";
            } else if (ui_str_eq_lit(pt, "Language Unlock")) {
                body = "Switch between 27 built-in\ncamera languages in RAM\nwith zero EEPROM writes.";
            } else if (ui_str_eq_lit(pt, "Flash Tuning")) {
                body = "TTL pre-flash delay fix,\n120fps EVF/DFD mode, M\nburst & Fn2 live preview.";
            } else if (ui_str_eq_lit(pt, "Sound FX")) {
                body = "Mute AF beep or load\ncustom 48kHz WAV sounds\nacross 28 camera slots.";
            } else if (ui_str_eq_lit(pt, "Plugin List")) {
                body = "View .s5p plugins loaded\nfrom A:\\MODS\\LIST.TXT\nand inspect memory info.";
            } else if (ui_str_eq_lit(pt, "System Setup")) {
                body = "Change UI style, save or\nreset settings, and check\nactive plugin count.";
            } else if (ui_str_eq_lit(pt, "Menu Theme")) {
                body = "Blend a custom RGB565\nwallpaper behind dark\nPanasonic menus.";
            } else if (ui_str_eq_lit(pt, "Controls")) {
                body = "Toggle TTL delay fix,\n120fps policy, M-burst\nand Fn2 live preview.";
            } else if (ui_str_eq_lit(pt, "Parameters")) {
                body = "Fine-tune TTL pre-flash\npower tiers and bright\nscene fallback thresholds.";
            } else if (ui_str_eq_lit(pt, "Status")) {
                body = "Inspect live EVF FPS,\nTTL metering state, burst\nstats and byte guards.";
            } else if (ui_str_eq_lit(pt, "Focus & Global")) {
                body = "Mute AF beep, toggle\nauto-load WAVs or reload\nall custom sound slots.";
            } else if (ui_str_eq_lit(pt, "28-Slot Manager")) {
                body = "Select any of 28 camera\nsound slots to preview,\nload WAV or restore stock.";
            }
        }
    } else {
        S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
        S5UiHandle vis_ids[S5_UI_MAX_ITEMS];
        uint32_t count = s5_ui_collect_visible_items(top->page, vis_ids, S5_UI_MAX_ITEMS);
        if (count > 0u && top->cursor < count) {
            const S5UiItemSpec *sp = s5_ui_get_item_spec(vis_ids[top->cursor]);
            row = (top->cursor >= top->scroll_top) ? (uint8_t)(top->cursor - top->scroll_top) : 0u;
            if (sp && sp->help && sp->help[0]) {
                title = sp->label ? sp->label : "Info";
                body  = sp->help;
            }
        }
    }

    if (out_title) *out_title = title;
    if (out_body)  *out_body  = body;
    if (out_row)   *out_row   = row;
    return (body && body[0]) ? 1 : 0;
}

static void ui_refresh_disp_help(void) {
    if (!s_disp_sticky) {
        s_help.active = 0u;
        return;
    }
    const char *title = 0, *body = 0;
    uint8_t row = 0u;
    if (!ui_resolve_current_help(&title, &body, &row)) {
        s_help.active = 0u;
        return;
    }
    ui_strcpy_lim(s_help.title, title ? title : "Info", sizeof(s_help.title));
    ui_strcpy_lim(s_help.body,  body,                   sizeof(s_help.body));
    s_help.anchor_row = row;
    s_help.active     = 1u;
}

static void ui_toggle_disp_help(void) {
    if (s_disp_sticky || s_help.active) {
        s_disp_sticky = 0u;
        s_help.active = 0u;
        return;
    }
    const char *title = 0, *body = 0;
    uint8_t row = 0u;
    if (!ui_resolve_current_help(&title, &body, &row))
        return;
    s_disp_sticky = 1u;
    ui_strcpy_lim(s_help.title, title ? title : "Info", sizeof(s_help.title));
    ui_strcpy_lim(s_help.body,  body,                   sizeof(s_help.body));
    s_help.anchor_row = row;
    s_help.active     = 1u;
}

static int ui_is_back_key(uint32_t key) {
    return (key == S5_UI_KEY_Q_MENU || key == S5_UI_KEY_PLAY ||
            key == S5_UI_KEY_DELETE || key == S5_UI_KEY_DELETE_LONG);
}

static int ui_is_shutter_key(uint32_t key) {
    return (key == S5_UI_KEY_SHUTTER_HALF || key == S5_UI_KEY_SHUTTER_FULL);
}

int s5_ui_handle_key(uint32_t key) {
    /* Physical key / dial input invalidates any in-flight touchscreen gesture so
     * pressing down on Page A, switching to Page B via physical key, then lifting
     * can NEVER activate an item on Page B. Exception: UP/DOWN inside a numeric
     * gauge keeps the exact same layout so rapid chevron arrow taps stay responsive. */
    int gauge_step = (s_drawer.active && s_drawer.kind == S5_UI_DRAWER_INT &&
                      (key == S5_UI_KEY_UP || key == S5_UI_KEY_DOWN));
    if ((s_dialog.active || g_ui_state.visible) && !gauge_step) {
        s_touch_epoch++;
#ifndef S5_HOST_TEST
        s_touch_down = 0u;
        s_touch_cur  = 0u;
#endif
    }

    /* 0. Active Modal Dialog captures ALL keys exclusively until dismissed! */
    if (s_dialog.active) {
        g_ui_state.key_events++;
        if (ui_is_shutter_key(key)) {
            void (*cb)(void *, int32_t) = s_dialog_cb;
            void *ctx = s_dialog_ctx;
            s_dialog_ctx = 0;
            s_dialog_cb = 0;
            if (cb) cb(ctx, -1);
            s5_ui_close(1);
            return 1;
        }
        s_touch_epoch++;
        /* Dismiss any previous info toast on the next physical key press */
        if (s_toast_msg[0]) {
            s_toast_msg[0] = '\0';
            s_toast_expire_ms = 0u;
        }
        if (s_dialog.btn_count == 2u &&
            (key == S5_UI_KEY_LEFT   || key == S5_UI_KEY_RIGHT ||
             key == S5_UI_KEY_UP     || key == S5_UI_KEY_DOWN  ||
             key == S5_UI_KEY_DIAL_L || key == S5_UI_KEY_DIAL_R)) {
            s_dialog.focus_btn = s_dialog.focus_btn ? 0u : 1u;
            ui_commit_now(1);
            return 1;
        }
        if (key == S5_UI_KEY_SET || key == S5_UI_KEY_CENTER) {
            int32_t chosen = (int32_t)s_dialog.focus_btn;
            void (*cb)(void *, int32_t) = s_dialog_cb;
            void *ctx = s_dialog_ctx;
            s_dialog.active = 0u;
            s_dialog_ctx = 0;
            s_dialog_cb = 0;
            g_ui_state.dialog_open = 0u;
            if (cb) cb(ctx, chosen);
            ui_commit_now(1);
            return 1;
        }
        if (ui_is_back_key(key)) {
            void (*cb)(void *, int32_t) = s_dialog_cb;
            void *ctx = s_dialog_ctx;
            s_dialog.active = 0u;
            s_dialog_ctx = 0;
            s_dialog_cb = 0;
            g_ui_state.dialog_open = 0u;
            if (cb) cb(ctx, -1);
            ui_commit_now(1);
            return 1;
        }
        return 1;
    }

    /* 1. If control panel is closed, let active HUDs inspect the key first */
    if (!g_ui_state.visible) {
        s5_atomic_fetch_add_u32(&s_ui_cb_depth, 1u);
        s5_dmb_sy();
        for (uint32_t h = 0u; h < S5_UI_MAX_HUDS; ++h) {
            if (s_huds[h].used && s_huds[h].visible && s_huds[h].spec.on_key) {
                if (s_huds[h].spec.on_key(s_huds[h].spec.ctx, key)) {
                    s5_dmb_sy();
                    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
                    g_ui_state.key_events++;
    s_touch_epoch++;
    /* Dismiss any previous info toast on the next physical key press */
    if (s_toast_msg[0]) {
        s_toast_msg[0] = '\0';
        s_toast_expire_ms = 0u;
    }
                    ui_commit_now(1);
                    return 1;
                }
            }
        }
        s5_dmb_sy();
        s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
        return 0;
    }

    g_ui_state.key_events++;
    if (ui_is_shutter_key(key)) {
        s5_ui_close(1);
        return 1;
    }
    s_touch_epoch++;
    /* Dismiss any previous info toast on the next physical key press */
    if (s_toast_msg[0]) {
        s_toast_msg[0] = '\0';
        s_toast_expire_ms = 0u;
    }

    /* 1a. Authentic Panasonic sticky DISP. help mode:
     *     - Pressing DISP. again (or LEFT / BACK) turns sticky DISP. OFF cleanly
     *     - UP / DOWN / DIAL keeps sticky DISP. ON and follows the newly highlighted row!
     *     - SET / CENTER / RIGHT turns sticky DISP. OFF and immediately activates the row */
    if (s_disp_sticky || s_help.active) {
        if (key == S5_UI_KEY_DISP || key == S5_UI_KEY_LEFT || ui_is_back_key(key)) {
            s_disp_sticky = 0u;
            s_help.active = 0u;
            ui_commit_now(1);
            return 1;
        }
        if (key == S5_UI_KEY_SET || key == S5_UI_KEY_CENTER || key == S5_UI_KEY_RIGHT) {
            s_disp_sticky = 0u;
            s_help.active = 0u;
            /* Fall through so SET/RIGHT opens drawer/subpage immediately */
        }
        /* UP / DOWN / DIAL_L / DIAL_R keep s_disp_sticky == 1 and refresh tooltip below! */
    }

    /* 1b. Active Right-Side Option Drawer captures keys exclusively until confirmed/cancelled */
    if (s_drawer.active) {
        if (key == S5_UI_KEY_DISP) {
            ui_toggle_disp_help();
        } else {
            ui_handle_drawer_key(key);
        }
        ui_commit_now(1);
        return 1;
    }

    ui_sync_active_content_page(0);

    S5UiHandle l1_ids[S5_UI_MAX_PAGES];
    S5UiHandle l2_ids[S5_UI_MAX_PAGES];
    uint32_t l1_cnt = ui_collect_l1_tabs(l1_ids, S5_UI_MAX_PAGES);
    S5UiHandle active_l1 = (l1_cnt > 0u) ? l1_ids[s_l1_sel] : S5_UI_PAGE_ROOT;
    uint32_t l2_cnt = ui_collect_l2_tabs(active_l1, l2_ids, S5_UI_MAX_PAGES);
    int is_subpage_theme = (s_ui_theme == S5_UI_THEME_S5_SUBPAGE);
    int use_drawer = (s_ui_theme == S5_UI_THEME_S5_SUBPAGE);

    /* 2. Left Primary Vertical Rail / Sub-Page Root Module List (一级菜单 / 根子项页) */
    if (s_focus_zone == S5_UI_FOCUS_L1) {
        if ((key == S5_UI_KEY_UP || key == S5_UI_KEY_DIAL_L) && l1_cnt > 0u) {
            s_l1_sel = (s_l1_sel == 0u) ? (uint8_t)(l1_cnt - 1u) : (uint8_t)(s_l1_sel - 1u);
            s_l2_sel = 0u;
            ui_sync_active_content_page(1);
            ui_refresh_disp_help();
        } else if ((key == S5_UI_KEY_DOWN || key == S5_UI_KEY_DIAL_R) && l1_cnt > 0u) {
            s_l1_sel = (uint8_t)((s_l1_sel + 1u >= l1_cnt) ? 0u : (s_l1_sel + 1u));
            s_l2_sel = 0u;
            ui_sync_active_content_page(1);
            ui_refresh_disp_help();
        } else if (key == S5_UI_KEY_RIGHT || key == S5_UI_KEY_SET || key == S5_UI_KEY_CENTER) {
            if (l2_cnt > 0u) {
                s_focus_zone = S5_UI_FOCUS_L2;
            } else if (s5_ui_collect_visible_items(s_nav[0].page, 0, S5_UI_MAX_ITEMS) > 0u) {
                s_focus_zone = S5_UI_FOCUS_LIST;
            }
        } else if (is_subpage_theme && key == S5_UI_KEY_LEFT) {
            s5_ui_close(1);
            return 1;
        } else if (key == S5_UI_KEY_DISP) {
            ui_toggle_disp_help();
        } else if (ui_is_back_key(key)) {
            s5_ui_close(1);
            return 1;
        }
        ui_commit_now(1);
        return 1;
    }

    /* 3. Left Secondary Vertical Rail / Sub-Page L2 Group List (二级菜单 / 子分组页) */
    if (s_focus_zone == S5_UI_FOCUS_L2) {
        if ((key == S5_UI_KEY_UP || key == S5_UI_KEY_DIAL_L) && l2_cnt > 0u) {
            s_l2_sel = (s_l2_sel == 0u) ? (uint8_t)(l2_cnt - 1u) : (uint8_t)(s_l2_sel - 1u);
            ui_sync_active_content_page(1);
            ui_refresh_disp_help();
        } else if ((key == S5_UI_KEY_DOWN || key == S5_UI_KEY_DIAL_R) && l2_cnt > 0u) {
            s_l2_sel = (uint8_t)((s_l2_sel + 1u >= l2_cnt) ? 0u : (s_l2_sel + 1u));
            ui_sync_active_content_page(1);
            ui_refresh_disp_help();
        } else if (key == S5_UI_KEY_RIGHT || key == S5_UI_KEY_SET || key == S5_UI_KEY_CENTER) {
            if (s5_ui_collect_visible_items(s_nav[0].page, 0, S5_UI_MAX_ITEMS) > 0u)
                s_focus_zone = S5_UI_FOCUS_LIST;
        } else if (key == S5_UI_KEY_LEFT) {
            s_focus_zone = S5_UI_FOCUS_L1;
        } else if (key == S5_UI_KEY_DISP) {
            ui_toggle_disp_help();
        } else if (ui_is_back_key(key)) {
            if (is_subpage_theme) {
                s_focus_zone = S5_UI_FOCUS_L1;
            } else {
                s5_ui_close(1);
                return 1;
            }
        }
        ui_commit_now(1);
        return 1;
    }

    /* 4. Right Content List / Settings Sub-Page Item List */
    S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
    uint32_t count = s5_ui_collect_visible_items(top->page, s_mgr_vis_ids, S5_UI_MAX_ITEMS);

    if ((key == S5_UI_KEY_UP || (is_subpage_theme && key == S5_UI_KEY_DIAL_L)) && count > 0u) {
        top->cursor = (top->cursor == 0u) ? (count - 1u) : (top->cursor - 1u);
        ui_clamp_nav_top();
        ui_refresh_disp_help();
    } else if ((key == S5_UI_KEY_DOWN || (is_subpage_theme && key == S5_UI_KEY_DIAL_R)) && count > 0u) {
        top->cursor = (top->cursor + 1u >= count) ? 0u : (top->cursor + 1u);
        ui_clamp_nav_top();
        ui_refresh_disp_help();
    } else if (!is_subpage_theme && key == S5_UI_KEY_DIAL_L && count > 0u) {
        ui_adjust_item(s_mgr_vis_ids[top->cursor], -1, 0);
    } else if (!is_subpage_theme && key == S5_UI_KEY_DIAL_R && count > 0u) {
        ui_adjust_item(s_mgr_vis_ids[top->cursor], +1, 0);
    } else if (key == S5_UI_KEY_LEFT) {
        if (g_ui_state.nav_depth > 1u) {
            g_ui_state.nav_depth--;
            ui_clamp_nav_top();
        } else if (l2_cnt > 0u) {
            s_focus_zone = S5_UI_FOCUS_L2;
        } else {
            s_focus_zone = S5_UI_FOCUS_L1;
        }
    } else if (key == S5_UI_KEY_RIGHT && count > 0u) {
        S5UiHandle cur_id = s_mgr_vis_ids[top->cursor];
        if (s_items[cur_id].spec.kind == S5_UI_SUBPAGE) {
            ui_adjust_item(cur_id, +1, 0);
        } else if (is_subpage_theme) {
            (void)ui_open_drawer(cur_id);
        }
    } else if ((key == S5_UI_KEY_SET || key == S5_UI_KEY_CENTER) && count > 0u) {
        S5UiHandle cur_id = s_mgr_vis_ids[top->cursor];
        if (!use_drawer || !ui_open_drawer(cur_id))
            ui_adjust_item(cur_id, +1, 1);
    } else if (key == S5_UI_KEY_DISP) {
        ui_toggle_disp_help();
    } else if (ui_is_back_key(key)) {
        if (g_ui_state.nav_depth > 1u) {
            g_ui_state.nav_depth--;
            ui_clamp_nav_top();
        } else if (is_subpage_theme) {
            s_focus_zone = (l2_cnt > 0u) ? S5_UI_FOCUS_L2 : S5_UI_FOCUS_L1;
        } else {
            s5_ui_close(1);
            return 1;
        }
    }

    /* Update live hash snapshot after user mutation so next ticker doesn't double-draw */
    top = &s_nav[g_ui_state.nav_depth - 1u];
    count = s5_ui_collect_visible_items(top->page, s_mgr_vis_ids, S5_UI_MAX_ITEMS);
    if (s_focus_zone == S5_UI_FOCUS_LIST && count > 0u && top->cursor < count) {
        S5UiHandle cur_id = s_mgr_vis_ids[top->cursor];
        if (s_items[cur_id].spec.flags & S5_UI_FLAG_LIVE) {
            s_items[cur_id].last_hash = ui_compute_item_hash(cur_id);
            s_items[cur_id].has_hash = 1u;
            s_items[cur_id].last_check_ms = g_ui_state.now_ms;
        }
    }

    ui_commit_now(1);
    return 1;
}

/* ========================= L3 PERIODIC LIVE TICKER ========================= */

void s5_ui_on_poll_tick(uint32_t elapsed_ms) {
    ui_sync_clock_ms((elapsed_ms == 0u) ? S5_UI_POLL_TICK_MS : elapsed_ms);

    int need_redraw = 0;
    int force_redraw = 0;

    /* 1. Toast expiration check (wrap-safe signed delta; forces immediate repaint!) */
    if (s_toast_msg[0] && s_toast_expire_ms != 0u &&
        (int32_t)(g_ui_state.now_ms - s_toast_expire_ms) >= 0) {
        s_toast_msg[0] = '\0';
        s_toast_expire_ms = 0u;
        need_redraw = 1;
        force_redraw = 1;
    }

    /* 2. Pending throttled L2 ui_invalidate() flush */
    if (g_ui_state.dirty && (g_ui_state.now_ms - s_last_commit_ms >= S5_UI_MIN_REFRESH_MS)) {
        need_redraw = 1;
    }

    /* 3. Visible L3 S5_UI_FLAG_LIVE items with FNV-1a dirty-diff suppression */
    if (g_ui_state.visible) {
        ui_clamp_nav_top();
        S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
        uint32_t count = s5_ui_collect_visible_items(top->page, s_mgr_vis_ids, S5_UI_MAX_ITEMS);
        uint32_t end_row = top->scroll_top + s5_ui_get_rows_per_page();
        if (end_row > count) end_row = count;

        for (uint32_t r = top->scroll_top; r < end_row; ++r) {
            S5UiHandle id = s_mgr_vis_ids[r];
            S5UiItemSlot *slot = &s_items[id];
            if (!(slot->spec.flags & S5_UI_FLAG_LIVE)) continue;
            uint32_t period = slot->spec.refresh_ms;
            if (period == 0u) period = S5_UI_DEFAULT_REFRESH_MS;
            if (period < S5_UI_MIN_REFRESH_MS) period = S5_UI_MIN_REFRESH_MS;
            if (slot->has_hash && (g_ui_state.now_ms - slot->last_check_ms) < period)
                continue;

            slot->last_check_ms = g_ui_state.now_ms;
            g_ui_state.live_tick_checks++;
            uint32_t h = ui_compute_item_hash(id);
            if (!slot->has_hash || h != slot->last_hash) {
                slot->last_hash = h;
                slot->has_hash = 1u;
                g_ui_state.live_diff_redraws++;
                need_redraw = 1;
            } else {
                g_ui_state.live_skipped_nochange++;
            }
        }
    }

    /* 4. Active HUD periodic refresh (gated out while Luminol menu is open,
     *    and out of Playback / Stock Menu / Dialogs on real HW) */
    int hud_tick_ok = g_ui_state.visible ? 0 : 1;
#ifndef S5_HOST_TEST
    if (hud_tick_ok) {
        uint8_t  va_m = *(const volatile uint8_t  *)(uintptr_t)0x08AA0CA7u;
        uint16_t scr  = *(const volatile uint16_t *)(uintptr_t)0x0B392E98u;
        if (va_m == 2u || (scr != 0u && scr != 0x1001u)) {
            hud_tick_ok = 0;
        } else if (scr == 0x1001u) {
            if (*(const volatile uint8_t  *)(uintptr_t)0x0B392E90u != 0u ||
                *(const volatile uint8_t  *)(uintptr_t)0x0B392E91u != 0u ||
                *(const volatile uint8_t  *)(uintptr_t)0x0B392E92u != 0u ||
                *(const volatile uint16_t *)(uintptr_t)0x0B392E94u != 0u ||
                *(const volatile uint8_t  *)(uintptr_t)0x0B392ED3u != 0u ||
                *(const volatile uint8_t  *)(uintptr_t)0x0B392ED4u != 0u) {
                hud_tick_ok = 0;
            }
        }
    }
#endif
    if (hud_tick_ok) {
        for (uint32_t h = 0u; h < S5_UI_MAX_HUDS; ++h) {
            if (!s_huds[h].used || !s_huds[h].visible || s_huds[h].spec.refresh_ms == 0u)
                continue;
            uint32_t period = s_huds[h].spec.refresh_ms;
            if (period < S5_UI_MIN_REFRESH_MS) period = S5_UI_MIN_REFRESH_MS;
            if ((g_ui_state.now_ms - s_huds[h].last_check_ms) >= period) {
                s_huds[h].last_check_ms = g_ui_state.now_ms;
                need_redraw = 1;
            }
        }
    }

    if (need_redraw)
        ui_commit_now(force_redraw);

#ifndef S5_HOST_TEST
    if (g_ui_diag.need_flush && !s5_ui_is_rendering()) {
        uint32_t dt_flush = g_ui_state.now_ms - s_last_diag_flush_ms;
        if (s_last_diag_flush_ms == 0u || dt_flush >= 1500u) {
            g_ui_diag.need_flush = 0u;
            s_last_diag_flush_ms = g_ui_state.now_ms;
            s5_ui_flush_diag_log();
        }
    }
#endif
}

/* ========================= UNIFIED KV CONFIG PERSISTENCE ========================= */

static S5KvHandle ui_item_kv_handle(const S5UiItemSlot *slot) {
    if (slot->owner_slot >= 0 && (uint32_t)slot->owner_slot < g_plugin_ledger.listed_count)
        return s5_kv_open_internal(g_plugin_ledger.records[slot->owner_slot].name, 0u);
    return s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
}

static void ui_item_kv_key(uint16_t item_id, char *buf, uint32_t cap) {
    ui_strcpy_lim(buf, "_ui.", cap);
    char nbuf[12];
    ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)item_id);
    ui_strcat_lim(buf, nbuf, cap);
}

int s5_ui_cfg_save(void) {
    uint32_t rec_cnt = 0u;
    for (uint32_t i = 0u; i < S5_UI_MAX_ITEMS; ++i) {
        if (!s_items[i].used) continue;
        const S5UiItemSpec *sp = &s_items[i].spec;
        if (!(sp->flags & S5_UI_FLAG_PERSIST) || !sp->get_val) continue;

        S5KvHandle h = ui_item_kv_handle(&s_items[i]);
        if (h == S5_KV_INVALID_HANDLE) continue;
        char key[20];
        ui_item_kv_key(sp->item_id, key, sizeof(key));
        if (s5_kv_set_i32(h, key, sp->get_val(sp->ctx)) == S5_KV_OK)
            rec_cnt++;
    }

    rec_cnt += (uint32_t)s5_key_cfg_save();

    if (s5_kv_flush() == S5_KV_OK) {
        g_ui_state.cfg_status = S5_UI_CFG_SAVED;
        g_ui_state.cfg_saved_records = rec_cnt;
        return (int)rec_cnt;
    }
    g_ui_state.cfg_status = S5_UI_CFG_NO_SD;
    return -1;
}

int s5_ui_cfg_load(void) {
    if (g_kv_state.entry_count == 0u) {
        g_ui_state.cfg_status = S5_UI_CFG_DEFAULT;
        g_ui_state.cfg_loaded_records = 0u;
        return 0;
    }

    uint32_t applied = 0u;
    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 1u);
    s5_dmb_sy();
    for (uint32_t i = 0u; i < S5_UI_MAX_ITEMS; ++i) {
        if (!s_items[i].used) continue;
        S5UiItemSpec *sp = &s_items[i].spec;
        if (!(sp->flags & S5_UI_FLAG_PERSIST) || !sp->set_val) continue;

        S5KvHandle h = ui_item_kv_handle(&s_items[i]);
        if (h == S5_KV_INVALID_HANDLE) continue;
        char key[20];
        ui_item_kv_key(sp->item_id, key, sizeof(key));
        int32_t val = 0;
        if (s5_kv_get_i32(h, key, &val) == S5_KV_OK) {
            sp->set_val(sp->ctx, val);
            applied++;
        }
    }
    s5_dmb_sy();
    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);

    applied += (uint32_t)s5_key_cfg_load();

    g_ui_state.cfg_status = (applied > 0u || g_kv_state.load_ok_slots != 0u)
                              ? S5_UI_CFG_LOADED : S5_UI_CFG_DEFAULT;
    g_ui_state.cfg_loaded_records = applied;
    return (int)applied;
}

/* ========================= BOOT FINALIZATION & GLOBAL SETTINGS ========================= */

static void ui_append_hex8(char *dst, uint32_t max_len, uint32_t v) {
    static const char HEX[] = "0123456789ABCDEF";
    char tmp[11];
    tmp[0] = '0';
    tmp[1] = 'x';
    for (uint32_t i = 0u; i < 8u; ++i)
        tmp[2u + i] = HEX[(v >> (28u - i * 4u)) & 0xFu];
    tmp[10] = '\0';
    ui_strcat_lim(dst, tmp, max_len);
}

void s5_ui_diag_event(const char *tag, uint32_t a, uint32_t b, uint32_t c) {
    uint32_t idx = (uint32_t)g_ui_diag.evt_head % S5_UI_DIAG_MAX_EVTS;
    S5UiDiagEventRec *er = &g_ui_diag.events[idx];
    er->ms = g_ui_state.now_ms;
    for (uint32_t i = 0u; i < 4u; ++i)
        er->tag[i] = (tag && tag[i]) ? tag[i] : ' ';
    er->a = a;
    er->b = b;
    er->c = c;
    g_ui_diag.evt_head = (uint8_t)((g_ui_diag.evt_head + 1u) % S5_UI_DIAG_MAX_EVTS);
    if (g_ui_diag.evt_count < S5_UI_DIAG_MAX_EVTS) g_ui_diag.evt_count++;
    g_ui_diag.need_flush = 1u;

    /* Mirror critical lifecycle/error events to warm-reboot persistent RAM ring log @ 0x07202040 */
    if (tag && (tag[0] == 'V' || tag[0] == 'E' || tag[0] == 'G' || tag[0] == 'C' || tag[0] == 'P')) {
        char line[64];
        line[0] = '[';
        line[1] = er->tag[0];
        line[2] = er->tag[1];
        line[3] = er->tag[2];
        line[4] = er->tag[3];
        line[5] = ']';
        line[6] = ' ';
        line[7] = '\0';
        ui_append_hex8(line, sizeof(line), a);
        ui_strcat_lim(line, " ", sizeof(line));
        ui_append_hex8(line, sizeof(line), b);
        ui_strcat_lim(line, " ", sizeof(line));
        ui_append_hex8(line, sizeof(line), c);
        ui_strcat_lim(line, "\n", sizeof(line));
        s5_log_str(line);
    }
}

void s5_ui_flush_diag_log(void) {
#ifdef S5_HOST_TEST
    return;
#else
    char *b = s_diag_buf;
    const uint32_t cap = (uint32_t)sizeof(s_diag_buf);
    char nbuf[16];
    b[0] = '\0';

    ui_strcat_lim(b, "=== S5_UI_DIAG ===\n", cap);
    ui_strcat_lim(b, "egl dpy=", cap); ui_append_hex8(b, cap, g_ui_diag.dpy);
    ui_strcat_lim(b, " surf=", cap);   ui_append_hex8(b, cap, g_ui_diag.surf);
    ui_strcat_lim(b, " ctx=", cap);    ui_append_hex8(b, cap, g_ui_diag.last_ctx);
    ui_strcat_lim(b, " api=", cap);    ui_append_hex8(b, cap, g_ui_diag.last_api);
    ui_strcat_lim(b, " draw=", cap);   ui_append_hex8(b, cap, g_ui_diag.last_draw_surf);
    ui_strcat_lim(b, "\n", cap);

    ui_strcat_lim(b, "surf qw_ok=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.qw_ok); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " qw=", cap);     ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.qw_val); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " qh_ok=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.qh_ok); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " qh=", cap);     ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.qh_val); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " used=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.used_w); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "x", cap);        ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.used_h); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "\n", cap);

    ui_strcat_lim(b, "gpu rdy=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.gpu_ready); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " reinit=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.gpu_reinit_cnt); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " ep=", cap);     ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.gpu_epoch); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "/", cap);        ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.egl_epoch); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " edst=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.egl_destroy_ctx_cnt); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " etrm=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.egl_terminate_cnt); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " rnd=", cap);    ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.render_count); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " skip=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.render_skip_cnt); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "\n", cap);

    ui_strcat_lim(b, "err vg=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.vg_err_cnt); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " last=", cap);   ui_append_hex8(b, cap, g_ui_state.last_vg_err);
    ui_strcat_lim(b, " stg=", cap);    ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.last_vg_stage); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " egl=", cap);    ui_append_hex8(b, cap, g_ui_state.last_egl_err);
    ui_strcat_lim(b, " ev=", cap);     ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.cache_evict_inter); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "/", cap);        ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.cache_evict_intra); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " pb1h=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_state.pb1_heal_cnt); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "\n", cap);

    ui_strcat_lim(b, "hdl pf=", cap);  ui_append_hex8(b, cap, g_ui_state.paint_fill);
    ui_strcat_lim(b, " ps=", cap);     ui_append_hex8(b, cap, g_ui_state.paint_stroke);
    ui_strcat_lim(b, " img=", cap);    ui_append_hex8(b, cap, g_ui_state.img_white);
    ui_strcat_lim(b, " octx=", cap);   ui_append_hex8(b, cap, g_ui_state.gpu_ctx);
    ui_strcat_lim(b, " ctr=", cap);    ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.prev_ctrans); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "\n", cap);

    ui_strcat_lim(b, "pb1 osd=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.pb1_osd_w); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "x", cap);        ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.pb1_osd_h); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " mode=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.pb1_mode_idx); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " vp=", cap);     ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.pb1_vp_w); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "x", cap);        ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.pb1_vp_h); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " msk=", cap);    ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.prev_masking); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " sci=", cap);    ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.prev_scissor); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "\n", cap);

    ui_strcat_lim(b, "mat_p=", cap); ui_append_hex8(b, cap, g_ui_diag.mat_path_sx);
    ui_strcat_lim(b, ",", cap);      ui_append_hex8(b, cap, g_ui_diag.mat_path_sy);
    ui_strcat_lim(b, ",", cap);      ui_append_hex8(b, cap, g_ui_diag.mat_path_tx);
    ui_strcat_lim(b, ",", cap);      ui_append_hex8(b, cap, g_ui_diag.mat_path_ty);
    ui_strcat_lim(b, " mat_i=", cap); ui_append_hex8(b, cap, g_ui_diag.mat_img_sx);
    ui_strcat_lim(b, ",", cap);      ui_append_hex8(b, cap, g_ui_diag.mat_img_sy);
    ui_strcat_lim(b, "\n", cap);

    S5UiRailView rv;
    s5_ui_get_rail_view(&rv);
    ui_strcat_lim(b, "rail zone=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rv.focus_zone); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " has_l2=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rv.has_l2); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " l1=", cap);       ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rv.l1_sel); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "/", cap);          ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rv.l1_count); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " l2=", cap);       ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rv.l2_sel); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "/", cap);          ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rv.l2_count); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " rx=", cap);       ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.rx); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " rw=", cap);       ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.rw); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "\n", cap);

    for (uint32_t r = 0u; r < g_ui_diag.row_count && r < S5_UI_DIAG_MAX_ROWS; ++r) {
        ui_strcat_lim(b, "row[", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)r); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, "] lw=", cap); ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.rows[r].lw); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " vw=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.rows[r].vw); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " bw=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.rows[r].lbl_w); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, "/", cap);     ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.rows[r].val_w); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " rx=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), g_ui_diag.rows[r].val_rx); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, "\n", cap);
    }

    ui_strcat_lim(b, "plg list=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_plugin_ledger.list_found); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " cnt=", cap);     ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_plugin_ledger.listed_count); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " ok=", cap);      ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_plugin_ledger.loaded_count); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, " err=", cap);     ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_plugin_ledger.failed_count); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "\n", cap);
    for (uint32_t i = 0u; i < g_plugin_ledger.listed_count && i < 8u; ++i) {
        ui_strcat_lim(b, "  P:", cap); ui_strcat_lim(b, g_plugin_ledger.records[i].name, cap);
        ui_strcat_lim(b, " st=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_plugin_ledger.records[i].status); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " rc=", cap); ui_fmt_int(nbuf, sizeof(nbuf), g_plugin_ledger.records[i].init_rc); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, "\n", cap);
    }

    ui_strcat_lim(b, "pages:\n", cap);
    for (uint32_t p = 0u; p < S5_UI_MAX_PAGES; ++p) {
        if (!s_pages[p].used) continue;
        ui_strcat_lim(b, "  pg=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)p); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " lv=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)s_pages[p].level); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " par=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)s_pages[p].parent_page); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " it=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)s5_ui_collect_visible_items((S5UiHandle)p, 0, S5_UI_MAX_ITEMS)); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " t=", cap);   ui_strcat_lim(b, s_pages[p].title ? s_pages[p].title : "", cap);
        ui_strcat_lim(b, "\n", cap);
    }

    ui_strcat_lim(b, "keys(", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.key_count); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "):\n", cap);
    uint32_t kc = (g_ui_diag.key_count > S5_UI_DIAG_MAX_KEYS) ? S5_UI_DIAG_MAX_KEYS : (uint32_t)g_ui_diag.key_count;
    for (uint32_t i = 0u; i < kc; ++i) {
        const S5UiDiagKeyRec *kr = &g_ui_diag.keys[i];
        ui_strcat_lim(b, "  b0=", cap); ui_append_hex8(b, cap, kr->b0_trig);
        ui_strcat_lim(b, "/", cap);     ui_append_hex8(b, cap, kr->b0_rep);
        ui_strcat_lim(b, " b1=", cap);  ui_append_hex8(b, cap, kr->b1_trig);
        ui_strcat_lim(b, " b2=", cap);  ui_append_hex8(b, cap, kr->b2_trig);
        ui_strcat_lim(b, " k=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kr->key); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " z=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kr->zone_before); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, "->", cap);    ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kr->zone_after); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " l1=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kr->l1_sel); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " l2=", cap);  ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kr->l2_sel); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " c=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kr->cursor); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " d=", cap);   ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kr->nav_depth); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, "\n", cap);
    }

    ui_strcat_lim(b, "evts(", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)g_ui_diag.evt_count); ui_strcat_lim(b, nbuf, cap);
    ui_strcat_lim(b, "):\n", cap);
    uint32_t ec = (g_ui_diag.evt_count > S5_UI_DIAG_MAX_EVTS) ? S5_UI_DIAG_MAX_EVTS : (uint32_t)g_ui_diag.evt_count;
    uint32_t estart = (g_ui_diag.evt_count < S5_UI_DIAG_MAX_EVTS) ? 0u : (uint32_t)g_ui_diag.evt_head;
    for (uint32_t i = 0u; i < ec; ++i) {
        const S5UiDiagEventRec *er = &g_ui_diag.events[(estart + i) % S5_UI_DIAG_MAX_EVTS];
        char tbuf[6];
        tbuf[0] = er->tag[0]; tbuf[1] = er->tag[1]; tbuf[2] = er->tag[2]; tbuf[3] = er->tag[3]; tbuf[4] = '\0';
        ui_strcat_lim(b, "  @", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)er->ms); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " ", cap);   ui_strcat_lim(b, tbuf, cap);
        ui_strcat_lim(b, " ", cap);   ui_append_hex8(b, cap, er->a);
        ui_strcat_lim(b, " ", cap);   ui_append_hex8(b, cap, er->b);
        ui_strcat_lim(b, " ", cap);   ui_append_hex8(b, cap, er->c);
        ui_strcat_lim(b, "\n", cap);
    }

    S5KeyCaptureInfo kcap;
    if (s5_key_get_last_capture(&kcap) == S5_OK) {
        const S5KeyDesc *kd = s5_key_get_desc(kcap.key_id);
        ui_strcat_lim(b, "last_key id=", cap); ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kcap.key_id); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " b=", cap);          ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kcap.bank); ui_strcat_lim(b, nbuf, cap);
        ui_strcat_lim(b, " m=", cap);          ui_append_hex8(b, cap, kcap.mask);
        ui_strcat_lim(b, " scr=", cap);        ui_append_hex8(b, cap, (uint32_t)kcap.screen_id);
        ui_strcat_lim(b, " dm=", cap);         ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)kcap.disp_mode); ui_strcat_lim(b, nbuf, cap);
        if (kd && kd->name) {
            ui_strcat_lim(b, " ", cap);
            ui_strcat_lim(b, kd->name, cap);
        }
        ui_strcat_lim(b, "\n", cap);
    }

    uint32_t len = 0u;
    while (len < cap && b[len]) len++;
    const volatile S5BootstrapEnv *env = (const volatile S5BootstrapEnv *)(uintptr_t)S5_BOOT_ENV_ADDR;
    const char *lp = (env->magic == S5_DK_ENV_MAGIC && env->drive_idx != 0u) ? "B:\\S5_UI.LOG" : "A:\\S5_UI.LOG";
    if (s5_file_write_all(lp, b, len) == S5_OK)
        g_ui_state.diag_flush_cnt++;
#endif
}

static const char *ui_plg_status_text(uint8_t status) {
    switch (status) {
    case S5_PLG_OK:        return "ON";
    case S5_PLG_ERR_OPEN:  return "Err:NotFound";
    case S5_PLG_ERR_HDR:   return "Err:Header";
    case S5_PLG_ERR_CRC:   return "Err:CRC";
    case S5_PLG_ERR_OOM:   return "Err:OOM";
    case S5_PLG_ERR_RELOC: return "Err:Reloc";
    case S5_PLG_ERR_INIT:  return "Err:Init";
    default:               return "Err:Unknown";
    }
}

static void ui_sys_fmt_global_summary(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    ui_fmt_int(buf, max_len, (int32_t)g_plugin_ledger.loaded_count);
    ui_strcat_lim(buf, " loaded", max_len);
}

static int32_t ui_sys_get_plg_ok(void *ctx) {
    const S5PluginRecord *rec = (const S5PluginRecord *)ctx;
    return (rec && rec->status == S5_PLG_OK) ? 1 : 0;
}

static void ui_sys_fmt_plg_status(void *ctx, char *buf, uint32_t max_len) {
    const S5PluginRecord *rec = (const S5PluginRecord *)ctx;
    ui_strcpy_lim(buf, rec ? ui_plg_status_text(rec->status) : "Unknown", max_len);
}

static void ui_sys_fmt_no_plg(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    ui_strcpy_lim(buf, g_plugin_ledger.list_found ? "Empty LIST.TXT" : "No LIST.TXT", max_len);
}

static void ui_sys_on_plg_detail(void *ctx) {
    const S5PluginRecord *rec = (const S5PluginRecord *)ctx;
    if (!rec) return;

    char nbuf[16];
    s_plg_dlg_msg[0] = '\0';
    ui_strcat_lim(s_plg_dlg_msg, "Status: ", sizeof(s_plg_dlg_msg));
    ui_strcat_lim(s_plg_dlg_msg, ui_plg_status_text(rec->status), sizeof(s_plg_dlg_msg));

    if (rec->status == S5_PLG_OK) {
        ui_strcat_lim(s_plg_dlg_msg, "\nCode: ", sizeof(s_plg_dlg_msg));
        ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rec->payload_size);
        ui_strcat_lim(s_plg_dlg_msg, nbuf, sizeof(s_plg_dlg_msg));
        ui_strcat_lim(s_plg_dlg_msg, " B   BSS: ", sizeof(s_plg_dlg_msg));
        ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rec->bss_size);
        ui_strcat_lim(s_plg_dlg_msg, nbuf, sizeof(s_plg_dlg_msg));
        ui_strcat_lim(s_plg_dlg_msg, " B\nBase: ", sizeof(s_plg_dlg_msg));
        ui_append_hex8(s_plg_dlg_msg, sizeof(s_plg_dlg_msg), rec->load_base);
    } else {
        ui_strcat_lim(s_plg_dlg_msg, "\nError: ", sizeof(s_plg_dlg_msg));
        ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)rec->status);
        ui_strcat_lim(s_plg_dlg_msg, nbuf, sizeof(s_plg_dlg_msg));
        ui_strcat_lim(s_plg_dlg_msg, "   RC: ", sizeof(s_plg_dlg_msg));
        ui_fmt_int(nbuf, sizeof(nbuf), rec->init_rc);
        ui_strcat_lim(s_plg_dlg_msg, nbuf, sizeof(s_plg_dlg_msg));
        ui_strcat_lim(s_plg_dlg_msg, "\nCheck MODS\\LIST.TXT", sizeof(s_plg_dlg_msg));
    }

    S5UiDialogSpec dlg;
    uint8_t *dp = (uint8_t *)&dlg;
    for (uint32_t i = 0u; i < sizeof(dlg); ++i) dp[i] = 0u;
    dlg.title    = rec->name;
    dlg.message  = s_plg_dlg_msg;
    dlg.btn_left = "OK";
    (void)s5_ui_show_dialog(&dlg);
}

static void ui_sys_on_save_cfg(void *ctx) {
    (void)ctx;
    int rc = s5_ui_cfg_save();
#ifndef S5_HOST_TEST
    s5_ui_flush_diag_log();
#endif
    if (rc >= 0)
        s5_ui_toast("Settings saved to SD", 1500u);
    else
        s5_ui_toast("Save failed: No SD card", 1500u);
}

static void ui_sys_reset_confirm_cb(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (btn_idx == 0)
        s5_ui_reset_defaults();
}

static void ui_sys_on_reset_defaults(void *ctx) {
    (void)ctx;
    static const S5UiDialogSpec dlg = {
        .title       = "Reset Defaults",
        .message     = "Reset all plugin settings\nto default values?",
        .btn_left    = "Yes",
        .btn_right   = "No",
        .default_btn = 1u,
        .on_result   = ui_sys_reset_confirm_cb,
    };
    (void)s5_ui_show_dialog(&dlg);
}

static const uint32_t k_bind_presets[] = {
    0u,
    S5_KEY_ID_AF_MODE,
    S5_KEY_ID_DELETE,
    S5_KEY_ID_FN2,
    S5_KEY_ID_DISP,
    S5_KEY_ID_AF_ON,
    S5_KEY_ID_MOVIE,
    S5_KEY_ID_LVF,
    S5_KEY_ID_LENS_FN,
    S5_KEY_ID_JOY_CENTER,
    S5_KEY_ID_ISO,
    S5_KEY_ID_WB,
    S5_KEY_ID_EXPOSE,
    S5_KEY_ID_GRIP_FN,
    S5_KEY_ID_AF_MF,
};
#define K_BIND_PRESET_CNT ((uint32_t)(sizeof(k_bind_presets) / sizeof(k_bind_presets[0])))

static void ui_sys_on_key_learn_dlg_res(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (btn_idx < 0 || btn_idx == 0)
        s5_key_learn_cancel();
}

static void ui_sys_on_key_learn_captured(void *ctx, const S5KeyCaptureInfo *cap) {
    (void)ctx;
    s5_ui_close_dialog();
    if (!cap) {
        s5_ui_toast("已取消按键绑定", 1200u);
        return;
    }
    if (s_learn_target_act < 0)
        return;
    if (s5_key_action_set_binding(s_learn_target_act, cap->key_id, cap->hold_key_id) == S5_OK) {
        g_ui_state.cfg_status = S5_UI_CFG_DIRTY;
        S5KeyBindingInfo bi;
        const S5KeyDesc *kd = s5_key_get_desc(cap->key_id);
        const S5KeyDesc *hd = (cap->hold_key_id != 0u) ? s5_key_get_desc(cap->hold_key_id) : 0;
        s_key_toast_buf[0] = '\0';
        ui_strcat_lim(s_key_toast_buf, "已绑定: ", sizeof(s_key_toast_buf));
        if (hd && hd->label) {
            ui_strcat_lim(s_key_toast_buf, hd->label, sizeof(s_key_toast_buf));
            ui_strcat_lim(s_key_toast_buf, "+", sizeof(s_key_toast_buf));
        }
        ui_strcat_lim(s_key_toast_buf, (kd && kd->label) ? kd->label : "按键", sizeof(s_key_toast_buf));
        if (s5_key_action_get_binding(s_learn_target_act, &bi) == S5_OK && bi.has_conflict)
            ui_strcat_lim(s_key_toast_buf, "(冲突)", sizeof(s_key_toast_buf));
        s5_ui_toast(s_key_toast_buf, 1600u);
    }
}

static void ui_sys_on_spy_captured(void *ctx, const S5KeyCaptureInfo *cap) {
    (void)ctx;
    s5_ui_close_dialog();
    if (!cap) {
        s5_ui_toast("已退出按键监听", 1200u);
        return;
    }
    const S5KeyDesc *kd = s5_key_get_desc(cap->key_id);
    s_key_toast_buf[0] = '\0';
    ui_strcat_lim(s_key_toast_buf, "捕获: ", sizeof(s_key_toast_buf));
    ui_strcat_lim(s_key_toast_buf, (kd && kd->label) ? kd->label : "未知", sizeof(s_key_toast_buf));
    ui_strcat_lim(s_key_toast_buf, " ", sizeof(s_key_toast_buf));
    ui_append_hex8(s_key_toast_buf, sizeof(s_key_toast_buf), cap->mask);
    s5_ui_toast(s_key_toast_buf, 1800u);
}

static int32_t ui_sys_get_action_preset(void *ctx) {
    S5KeyHandle ah = (S5KeyHandle)(intptr_t)ctx;
    S5KeyBindingInfo bi;
    if (s5_key_action_get_binding(ah, &bi) != S5_OK || bi.key_id == 0u)
        return 0;
    if (bi.hold_key_id == 0u) {
        for (uint32_t i = 0u; i < K_BIND_PRESET_CNT; ++i) {
            if (k_bind_presets[i] == bi.key_id)
                return (int32_t)i;
        }
    }
    return 1;
}

static void ui_sys_set_action_preset(void *ctx, int32_t v) {
    S5KeyHandle ah = (S5KeyHandle)(intptr_t)ctx;
    uint32_t idx = (v >= 0 && (uint32_t)v < K_BIND_PRESET_CNT) ? (uint32_t)v : 0u;
    (void)s5_key_action_set_binding(ah, k_bind_presets[idx], 0u);
}

static void ui_sys_fmt_action_binding(void *ctx, char *buf, uint32_t max_len) {
    S5KeyHandle ah = (S5KeyHandle)(intptr_t)ctx;
    S5KeyBindingInfo bi;
    if (s5_key_action_get_binding(ah, &bi) != S5_OK || bi.key_id == 0u) {
        ui_strcpy_lim(buf, "未绑定", max_len);
        return;
    }
    buf[0] = '\0';
    if (bi.has_conflict)
        ui_strcat_lim(buf, "[冲突]", max_len);
    if (bi.hold_key_id != 0u) {
        const S5KeyDesc *hd = s5_key_get_desc(bi.hold_key_id);
        ui_strcat_lim(buf, (hd && hd->label) ? hd->label : "组合", max_len);
        ui_strcat_lim(buf, "+", max_len);
    }
    const S5KeyDesc *kd = s5_key_get_desc(bi.key_id);
    ui_strcat_lim(buf, (kd && kd->label) ? kd->label : "已绑定", max_len);
}

static void ui_sys_on_action_learn(void *ctx) {
    S5KeyHandle ah = (S5KeyHandle)(intptr_t)ctx;
    s_learn_target_act = ah;
    ui_strcpy_lim(s_key_learn_msg,
                  "请按下要绑定的按键\n(支持按住修饰键组合)\n半按快门取消",
                  sizeof(s_key_learn_msg));
    S5UiDialogSpec dlg;
    uint8_t *dp = (uint8_t *)&dlg;
    for (uint32_t i = 0u; i < sizeof(dlg); ++i) dp[i] = 0u;
    dlg.title     = s5_key_action_get_label(ah);
    dlg.message   = s_key_learn_msg;
    dlg.btn_left  = "取消";
    dlg.on_result = ui_sys_on_key_learn_dlg_res;
    if (s5_key_learn_start(ui_sys_on_key_learn_captured, 0) == S5_OK)
        (void)s5_ui_show_dialog(&dlg);
}

static void ui_sys_fmt_spy_last(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    S5KeyCaptureInfo cap;
    if (s5_key_get_last_capture(&cap) != S5_OK) {
        ui_strcpy_lim(buf, "按SET捕获", max_len);
        return;
    }
    const S5KeyDesc *kd = s5_key_get_desc(cap.key_id);
    char nbuf[12];
    buf[0] = '\0';
    ui_strcat_lim(buf, (kd && kd->label) ? kd->label : "未知", max_len);
    ui_strcat_lim(buf, " #", max_len);
    ui_fmt_int(nbuf, sizeof(nbuf), (int32_t)cap.key_id);
    ui_strcat_lim(buf, nbuf, max_len);
}

static void ui_sys_on_spy_start(void *ctx) {
    (void)ctx;
    ui_strcpy_lim(s_key_learn_msg,
                  "按键监听模式已开启\n请按任意物理键查看定义\n半按快门取消",
                  sizeof(s_key_learn_msg));
    static const S5UiDialogSpec dlg = {
        .title     = "按键诊断监听",
        .message   = s_key_learn_msg,
        .btn_left  = "取消",
        .on_result = ui_sys_on_key_learn_dlg_res,
    };
    if (s5_key_learn_start(ui_sys_on_spy_captured, 0) == S5_OK)
        (void)s5_ui_show_dialog(&dlg);
}

static int32_t ui_sys_get_theme(void *ctx) {
    (void)ctx;
    return (int32_t)s_ui_theme;
}

static void ui_sys_set_theme(void *ctx, int32_t new_val) {
    (void)ctx;
    s5_ui_set_theme((uint8_t)new_val);
}

void s5_ui_finalize_boot(void) {
    s5_ui_set_loading_owner(-1);

    /* Built-in top-level modules (flat Power Save Mode hierarchy — zero extra L2 click!):
     *   1. Plugin List  (lists every enabled/listed plugin in LIST.TXT; SET pops detail dialog)
     *   2. System Setup (UI Style / Save Settings / Reset Defaults / Active Plugins) */
    S5UiHandle l1_plgs = s5_ui_add_l1_tab("Plugin List", S5_UI_FOURCC_SYS);
    if (l1_plgs >= 0) {
        if (g_plugin_ledger.listed_count == 0u) {
            static const S5UiItemSpec no_plg = {
                .plugin_fourcc = S5_UI_FOURCC_SYS,
                .item_id       = 0xF100u,
                .kind          = S5_UI_INFO,
                .label         = "No Plugins Enabled",
                .format_val    = ui_sys_fmt_no_plg,
            };
            (void)s5_ui_register_item(l1_plgs, &no_plg);
        } else {
            for (uint32_t i = 0u; i < g_plugin_ledger.listed_count && i < S5_PLUGIN_MAX_COUNT; ++i) {
                S5PluginRecord *rec = &g_plugin_ledger.records[i];
                S5UiItemSpec plg_row;
                uint8_t *rp = (uint8_t *)&plg_row;
                for (uint32_t k = 0u; k < sizeof(plg_row); ++k) rp[k] = 0u;
                plg_row.plugin_fourcc = S5_UI_FOURCC_SYS;
                plg_row.item_id       = (uint16_t)(0xF100u + i);
                plg_row.kind          = S5_UI_ACTION;
                plg_row.flags         = (rec->status == S5_PLG_OK) ? S5_UI_FLAG_HIGHLIGHT_ON : S5_UI_FLAG_NONE;
                plg_row.label         = rec->name;
                plg_row.ctx           = (void *)rec;
                plg_row.get_val       = ui_sys_get_plg_ok;
                plg_row.format_val    = ui_sys_fmt_plg_status;
                plg_row.on_action     = ui_sys_on_plg_detail;
                plg_row.help          = "Press SET to view code,\nBSS memory size, status,\nand base DRAM address.";
                (void)s5_ui_register_item(l1_plgs, &plg_row);
            }
        }
    }

    S5UiHandle l1_keymap = s5_ui_add_l1_tab("按键映射", S5_UI_FOURCC_SYS);
    if (l1_keymap >= 0) {
        uint32_t act_cnt = s5_key_action_count();
        if (act_cnt == 0u) {
            static const S5UiItemSpec no_act = {
                .plugin_fourcc = S5_UI_FOURCC_SYS,
                .item_id       = 0xF200u,
                .kind          = S5_UI_INFO,
                .label         = "暂无可绑定动作",
            };
            (void)s5_ui_register_item(l1_keymap, &no_act);
        } else {
            for (uint32_t i = 0u; i < act_cnt && i < S5_KEY_MAX_ACTIONS; ++i) {
                S5KeyHandle ah = s5_key_action_get_handle_at(i);
                if (ah < 0) continue;
                S5UiItemSpec act_row;
                uint8_t *ap = (uint8_t *)&act_row;
                for (uint32_t k = 0u; k < sizeof(act_row); ++k) ap[k] = 0u;
                act_row.plugin_fourcc = S5_UI_FOURCC_SYS;
                act_row.item_id       = (uint16_t)(0xF201u + i);
                act_row.kind          = S5_UI_INT;
                act_row.flags         = S5_UI_FLAG_HIGHLIGHT_ON;
                act_row.label         = s5_key_action_get_label(ah);
                act_row.int_min       = 0;
                act_row.int_max       = (int16_t)(K_BIND_PRESET_CNT - 1u);
                act_row.int_step      = 1;
                act_row.ctx           = (void *)(intptr_t)ah;
                act_row.get_val       = ui_sys_get_action_preset;
                act_row.set_val       = ui_sys_set_action_preset;
                act_row.format_val    = ui_sys_fmt_action_binding;
                act_row.on_action     = ui_sys_on_action_learn;
                (void)s5_ui_register_item(l1_keymap, &act_row);
            }
        }
        static const S5UiItemSpec spy_row = {
            .plugin_fourcc = S5_UI_FOURCC_SYS,
            .item_id       = 0xF220u,
            .kind          = S5_UI_ACTION,
            .flags         = S5_UI_FLAG_LIVE,
            .refresh_ms    = 200u,
            .label         = "按键诊断监听",
            .format_val    = ui_sys_fmt_spy_last,
            .on_action     = ui_sys_on_spy_start,
        };
        (void)s5_ui_register_item(l1_keymap, &spy_row);
    }

    S5UiHandle l1_cfg = s5_ui_add_l1_tab("System Setup", S5_UI_FOURCC_SYS);
    if (l1_cfg >= 0) {
        static const char *const k_theme_labels[S5_UI_THEME_COUNT] = {
            "S5 Sub-Page",
            "Minimal",
        };
        static const S5UiItemSpec sys_theme = {
            .plugin_fourcc = S5_UI_FOURCC_SYS,
            .item_id       = 0xF001u,
            .kind          = S5_UI_ENUM,
            .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label         = "UI Style",
            .enum_labels   = k_theme_labels,
            .enum_count    = S5_UI_THEME_COUNT,
            .get_val       = ui_sys_get_theme,
            .set_val       = ui_sys_set_theme,
            .help          = "Select menu style:\nS5 Sub-Page or Minimal.",
        };
        static const S5UiItemSpec sys_save = {
            .plugin_fourcc = S5_UI_FOURCC_SYS,
            .item_id       = 0xF002u,
            .kind          = S5_UI_ACTION,
            .label         = "Save Settings",
            .on_action     = ui_sys_on_save_cfg,
            .help          = "Save all settings now to\ndual-slot A/B storage\non the SD card.",
        };
        static const S5UiItemSpec sys_reset = {
            .plugin_fourcc = S5_UI_FOURCC_SYS,
            .item_id       = 0xF003u,
            .kind          = S5_UI_ACTION,
            .label         = "Reset Defaults",
            .on_action     = ui_sys_on_reset_defaults,
            .help          = "Restore all Luminol and\nplugin settings back to\nfactory defaults.",
        };
        static const S5UiItemSpec sys_cnt = {
            .plugin_fourcc = S5_UI_FOURCC_SYS,
            .item_id       = 0xF004u,
            .kind          = S5_UI_INFO,
            .label         = "Active Plugins",
            .format_val    = ui_sys_fmt_global_summary,
            .help          = "Shows loaded .s5p count\nversus total plugins in\nA:\\MODS\\LIST.TXT.",
        };
        (void)s5_ui_register_item(l1_cfg, &sys_theme);
        (void)s5_ui_register_item(l1_cfg, &sys_save);
        (void)s5_ui_register_item(l1_cfg, &sys_reset);
        (void)s5_ui_register_item(l1_cfg, &sys_cnt);
    }

    (void)s5_ui_cfg_load();
    ui_sync_active_content_page(1);
}

/* ========================= SYNTHETIC KEY INJECTION (DEVLINK) ========================= */

static volatile uint32_t s_injected_key = 0u;

#define TOUCH_FLAG_PREVIEW  0x00010000u

#ifndef S5_HOST_TEST
static void ui_queue_touch(uint32_t epoch, uint32_t flags, uint16_t action) {
    uint32_t cmd = ((epoch & 0x7FFFu) << 17) | (flags & TOUCH_FLAG_PREVIEW) | (uint32_t)action;
    (void)__sync_lock_test_and_set(&s_pending_touch, cmd);
}

static void ui_touch_jump_page(uint32_t target_sel, uint32_t page_idx) {
    if (target_sel == 1u) {
        if (!s_drawer.active || s_drawer.count <= S5_UI_SUBPAGE_ROWS) return;
        uint32_t target = page_idx * S5_UI_SUBPAGE_ROWS;
        if (target >= s_drawer.count) {
            uint32_t last_p = ((uint32_t)s_drawer.count - 1u) / S5_UI_SUBPAGE_ROWS;
            target = last_p * S5_UI_SUBPAGE_ROWS;
        }
        s_drawer.scroll = (uint8_t)target;
        s_drawer.sel    = (uint8_t)target;
        ui_commit_now(1);
        return;
    }
    if (s_drawer.active) return;

    uint32_t page_rows = s5_ui_get_rows_per_page();
    if (page_rows == 0u) page_rows = S5_UI_SUBPAGE_ROWS;

    if (target_sel == 2u) {
        uint32_t cnt = ui_collect_l1_tabs(0, S5_UI_MAX_PAGES);
        if (cnt <= page_rows) return;
        uint32_t target = page_idx * page_rows;
        if (target >= cnt) target = ((cnt - 1u) / page_rows) * page_rows;
        s_l1_scroll  = (uint8_t)target;
        s_l1_sel     = (uint8_t)target;
        s_focus_zone = S5_UI_FOCUS_L1;
        ui_sync_active_content_page(1);
        ui_refresh_disp_help();
        ui_commit_now(1);
    } else if (target_sel == 3u) {
        S5UiHandle l1_ids[S5_UI_MAX_PAGES];
        uint32_t l1_cnt = ui_collect_l1_tabs(l1_ids, S5_UI_MAX_PAGES);
        if (l1_cnt == 0u || s_l1_sel >= l1_cnt) return;
        uint32_t cnt = ui_collect_l2_tabs(l1_ids[s_l1_sel], 0, S5_UI_MAX_PAGES);
        if (cnt <= page_rows) return;
        uint32_t target = page_idx * page_rows;
        if (target >= cnt) target = ((cnt - 1u) / page_rows) * page_rows;
        s_l2_scroll  = (uint8_t)target;
        s_l2_sel     = (uint8_t)target;
        s_focus_zone = S5_UI_FOCUS_L2;
        ui_sync_active_content_page(1);
        ui_refresh_disp_help();
        ui_commit_now(1);
    } else if (target_sel == 0u && g_ui_state.nav_depth > 0u) {
        S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
        uint32_t cnt = s5_ui_collect_visible_items(top->page, 0, S5_UI_MAX_ITEMS);
        if (cnt <= page_rows) return;
        uint32_t target = page_idx * page_rows;
        if (target >= cnt) target = ((cnt - 1u) / page_rows) * page_rows;
        top->scroll_top = target;
        top->cursor     = target;
        s_focus_zone    = S5_UI_FOCUS_LIST;
        ui_refresh_disp_help();
        ui_commit_now(1);
    }
}

static void ui_apply_touch(uint32_t command) {
    int preview = (command & TOUCH_FLAG_PREVIEW) != 0u;
    uint32_t kind = (command >> 8) & 0xFFu;
    uint32_t index = command & 0xFFu;
    if (s_dialog.active) {
        if (kind == S5_UI_TOUCH_DIALOG && index < s_dialog.btn_count) {
            s_dialog.focus_btn = (uint8_t)index;
            if (preview) {
                ui_commit_now(1);
            } else {
                s_touch_epoch++;
                (void)s5_ui_handle_key(S5_UI_KEY_SET);
            }
        } else if (!preview && kind == S5_UI_TOUCH_BACK) {
            s_touch_epoch++;
            (void)s5_ui_handle_key(S5_UI_KEY_Q_MENU);
        }
        return;
    }
    if (!g_ui_state.visible) return;
    if (kind == S5_UI_TOUCH_TOAST) {
        s_toast_msg[0] = '\0';
        s_toast_expire_ms = 0u;
        s_touch_epoch++;
        ui_commit_now(1);
    } else if (kind == S5_UI_TOUCH_BACK) {
        uint32_t key = (!s_drawer.active && !s_disp_sticky && s_focus_zone == S5_UI_FOCUS_L1)
                     ? S5_UI_KEY_Q_MENU : S5_UI_KEY_LEFT;
        s_touch_epoch++;
        (void)s5_ui_handle_key(key);
    } else if (kind == S5_UI_TOUCH_KEY) {
        /* Stepping UP/DOWN inside a numeric gauge keeps the exact same layout — don't bump
         * s_touch_epoch so rapid consecutive taps on the chevron arrows never drop! */
        int keep_layout = (s_drawer.active && s_drawer.kind == S5_UI_DRAWER_INT &&
                           (index == S5_UI_KEY_UP || index == S5_UI_KEY_DOWN));
        if (!keep_layout) s_touch_epoch++;
        (void)s5_ui_handle_key(index);
    } else if (kind == S5_UI_TOUCH_SCROLL) {
        uint32_t target_sel = (index >> 6) & 3u;
        uint32_t page_idx   = index & 0x3Fu;
        if (s_drawer.active != (target_sel == 1u)) return;
        s_touch_epoch++;
        ui_touch_jump_page(target_sel, page_idx);
    } else if (s_drawer.active) {
        if (kind == S5_UI_TOUCH_OPTION && index < s_drawer.count) {
            s_drawer.sel = (uint8_t)index;
            if (preview) {
                ui_commit_now(1);
            } else {
                s_touch_epoch++;
                (void)s5_ui_handle_key(S5_UI_KEY_SET);
            }
        } else if (kind == S5_UI_TOUCH_GAUGE && s_drawer.kind == S5_UI_DRAWER_INT) {
            const S5UiItemSpec *sp = s5_ui_get_item_spec(s_drawer.item);
            if (!sp || !sp->set_val || index > 100u) return;
            int32_t span = (int32_t)sp->int_max - (int32_t)sp->int_min;
            int32_t step = sp->int_step > 0 ? sp->int_step : 1;
            int32_t delta = ((span * (int32_t)index + 50) / 100 + step / 2) / step * step;
            if (delta > span || index == 100u) delta = span;
            s_drawer.cur_val = (int32_t)sp->int_min + delta;
            sp->set_val(sp->ctx, s_drawer.cur_val);
            ui_commit_now(1);
        }
    } else if (kind == S5_UI_TOUCH_L1 || kind == S5_UI_TOUCH_L2) {
        S5UiRailView rail;
        s5_ui_get_rail_view(&rail);
        if (kind == S5_UI_TOUCH_L1 && index < rail.l1_count) {
            if (s_l1_sel != index) s_l2_sel = 0u;
            s_l1_sel = (uint8_t)index;
            s_focus_zone = S5_UI_FOCUS_L1;
        } else if (kind == S5_UI_TOUCH_L2 && index < rail.l2_count) {
            s_l2_sel = (uint8_t)index;
            s_focus_zone = S5_UI_FOCUS_L2;
        } else {
            return;
        }
        if (preview) {
            ui_refresh_disp_help();
            ui_commit_now(1);
        } else {
            s_touch_epoch++;
            ui_sync_active_content_page(1);
            (void)s5_ui_handle_key(S5_UI_KEY_SET);
        }
    } else if (kind == S5_UI_TOUCH_ITEM) {
        S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
        uint32_t count = s5_ui_collect_visible_items(top->page, s_mgr_vis_ids, S5_UI_MAX_ITEMS);
        for (uint32_t i = 0; i < count; ++i) {
            if ((uint32_t)s_mgr_vis_ids[i] != index) continue;
            top->cursor = i;
            s_focus_zone = S5_UI_FOCUS_LIST;
            if (preview) {
                ui_refresh_disp_help();
                ui_commit_now(1);
            } else {
                s_touch_epoch++;
                ui_clamp_nav_top();
                (void)s5_ui_handle_key(S5_UI_KEY_SET);
            }
            break;
        }
    }
}

static void ui_drain_touch(void) {
    if (s_pending_touch == 0u) return;
    uint32_t command = __sync_lock_test_and_set(&s_pending_touch, 0u);
    if (command != 0u && (command >> 17) == (s_touch_epoch & 0x7FFFu))
        ui_apply_touch(command);
}
#endif

void s5_ui_inject_key(uint32_t key) {
    s_injected_key = key;
#ifndef S5_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
#endif
}

int s5_ui_drain_injected_key(void) {
    if (s_injected_key == 0u) return 0; /* Lock-free fast-path for ~100 Hz idle uiTSK heartbeat */
    uint32_t key = __sync_lock_test_and_set(&s_injected_key, 0u);
    if (key == 0u) return 0;
    if (key == S5_UI_KEY_OPEN_PANEL) {
        s5_ui_open(S5_UI_PAGE_ROOT);
        return 1;
    }
    if (key == S5_UI_KEY_CLOSE_PANEL) {
        s5_ui_close(1);
        return 1;
    }
    return s5_ui_handle_key(key);
}

/* ========================= PURE-C DYNAMIC HOOK CALLBACKS ========================= */

#ifndef S5_HOST_TEST
/* Entry #1: Setup -> Others -> Online Manual (0x0685942A: BL 0x068A35A6)
 * Returns cleanly to 0x0685942E -> 0x068598D0 -> auto commit_ui! */
static void ui_hook_online_manual(uint32_t mode, uint32_t flag) {
    (void)mode;
    (void)flag;
    s5_ui_open(S5_UI_PAGE_ROOT);
    /* Absorb any in-flight/bouncing SET/RIGHT from the native menu press that opened Luminol! */
    s_last_consumed_seq = s_poll_seq;
    s_open_guard_until_ms = g_ui_state.now_ms + 200u;
}

/* Entry #2: Soft key dispatch (0x064759C6) — used by QEMU & serial test injection */
static void ui_hook_soft_key(uint32_t *ev) {
    if (ev && ev[1] == 1u) {
        if ((g_ui_state.visible || g_ui_state.dialog_open) &&
            s_open_guard_until_ms != 0u && g_ui_state.now_ms < s_open_guard_until_ms) {
            return;
        }
        if (s5_ui_handle_key(ev[0]))
            return;
    }
    if (s_next_soft_key)
        s_next_soft_key(ev);
}

static int  ui_try_install_postboot1_hooks(void);
extern void s5_devlink_poll_heal(void);
extern void s5_photo_poll_heal(void);

/* Entry #2B: uiTSK Periodic Heartbeat (0x06475E62: BL 0x06832C1C)
 * Runs continuously inside native uiTSK (~100 Hz even when idle with zero key presses!).
 *   1. Drains synthetic DevLink keys on EVERY beat (<=10 ms latency, 100% thread-safe on uiTSK).
 *   2. Advances real 1 ms SYSTIM clock (0x08AB6394) every 50 ms so Toasts auto-dismiss right
 *      on time and S5_UI_FLAG_LIVE items auto-refresh without pressing any button.
 *   3. Periodically self-heals 05_postboot1 & 09_postboot5 hooks even when idle. */
static void ui_hook_heartbeat(void) {
    ui_drain_touch();
    (void)s5_ui_drain_injected_key();
    uint32_t hw = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
    if (hw != 0u) {
        if (!s_hw_ms_init || (hw - s_last_hb_ms) >= 50u) {
            s_last_hb_ms = hw;
            s5_ui_ensure_cjk_font();
            if (g_ui_state.visible || g_ui_state.dialog_open ||
                s_toast_msg[0] || g_ui_state.dirty || s5_ui_has_active_huds()) {
                s5_ui_on_poll_tick(0u);
            }
            if ((++s_hb_div & 7u) == 0u) {
                (void)ui_try_install_postboot1_hooks();
                s5_devlink_poll_heal();
                s5_photo_poll_heal();
            }
        }
    }
    if (s_next_ui_heartbeat)
        s_next_ui_heartbeat();
}

static const uint16_t *ui_hook_osd_get_str(uint32_t str_id);
static uint16_t ui_hook_osd_get_char(uint32_t str_id, uint32_t char_idx);

enum {
    REAR_TOUCH_DOWN = 1u,
    REAR_TOUCH_UP = 2u,
    REAR_TOUCH_MOVE = 3u,
    REAR_TOUCH_WIDTH = 640u,
    REAR_TOUCH_HEIGHT = 480u,
};

static int ui_touch_kind_has_focus(uint32_t kind) {
    return (kind == S5_UI_TOUCH_L1 || kind == S5_UI_TOUCH_L2 ||
            kind == S5_UI_TOUCH_ITEM || kind == S5_UI_TOUCH_OPTION ||
            kind == S5_UI_TOUCH_DIALOG);
}

/* Authentic Panasonic S5D rear touchscreen state machine (zero conflicting drag modes!):
 *   - DOWN on row/option/dialog: immediately highlights it in #FFB316 amber
 *   - MOVE across rows/options/dialog: smoothly slides the amber highlight under your finger
 *   - UP on row/option/dialog: selects & enters whichever row is highlighted under your finger
 *     (sliding off the list/dialog before releasing cancels cleanly)
 *   - Top-right [ ▲ ] / [ ▼ ] page buttons (S5_UI_TOUCH_SCROLL): 1-tap clean full-page jump
 *   - 15-segment numeric gauge (S5_UI_TOUCH_GAUGE): tap or drag vertically live */
static uint16_t ui_track_rear_touch(uint32_t event, int32_t x, int32_t y) {
    uint32_t epoch = s_touch_epoch;
    if (event == REAR_TOUCH_DOWN) {
        uint16_t hit = s5_ui_touch_hit((uint32_t)x + 1u, (uint32_t)y + 1u,
                                       REAR_TOUCH_WIDTH, REAR_TOUCH_HEIGHT);
        s_touch_down = hit;
        s_touch_cur = hit;
        s_touch_down_epoch = epoch;
        uint32_t kind = hit >> 8;
        if (kind == S5_UI_TOUCH_GAUGE) {
            s_gauge_down_val = s_drawer.cur_val;
            s_gauge_dragged  = 0u;
            ui_queue_touch(epoch, 0u, hit);
        } else if (ui_touch_kind_has_focus(kind)) {
            ui_queue_touch(epoch, TOUCH_FLAG_PREVIEW, hit);
        }
        return hit;
    }

    uint16_t start = s_touch_down;
    uint32_t kind = start >> 8;
    if (!start) return 0u;
    if (epoch != s_touch_down_epoch) {
        s_touch_down = 0u;
        s_touch_cur = 0u;
        return 0u;
    }

    uint16_t hit = s5_ui_touch_hit((uint32_t)x + 1u, (uint32_t)y + 1u,
                                   REAR_TOUCH_WIDTH, REAR_TOUCH_HEIGHT);

    if (event == REAR_TOUCH_MOVE) {
        if (kind == S5_UI_TOUCH_GAUGE) {
            if ((hit >> 8) == S5_UI_TOUCH_GAUGE && hit != s_touch_cur) {
                s_touch_cur = hit;
                s_gauge_dragged = 1u;
                ui_queue_touch(epoch, 0u, hit);
                return hit;
            }
            return 0u;
        }
        if (ui_touch_kind_has_focus(kind) && (hit >> 8) == kind && hit != s_touch_cur) {
            s_touch_cur = hit;
            ui_queue_touch(epoch, TOUCH_FLAG_PREVIEW, hit);
            return hit;
        }
        return 0u;
    }

    if (event != REAR_TOUCH_UP) return 0u;
    s_touch_down = 0u;
    s_touch_cur = 0u;
    if ((hit >> 8) != kind) return 0u;

    uint16_t result = 0u;
    if (kind == S5_UI_TOUCH_GAUGE) {
        /* Authentic Panasonic Headphone Volume logic: tapping the bar at its current value
         * (without dragging) confirms & closes the gauge cleanly! */
        if (!s_gauge_dragged && s_drawer.active && s_drawer.kind == S5_UI_DRAWER_INT &&
            s_drawer.cur_val == s_gauge_down_val) {
            result = S5_UI_TOUCH_ACTION(S5_UI_TOUCH_KEY, S5_UI_KEY_SET);
        } else {
            result = hit;
        }
    } else if (ui_touch_kind_has_focus(kind)) {
        result = hit;
    } else if (hit == start) {
        result = hit;
    }
    if (result)
        ui_queue_touch(epoch, 0u, result);
    return result;
}

/* uiTSK001 message 0x11F410. Stock consumes the 22-byte payload here,
 * before branching to the menu or forwarding to Postboot1. */
static void ui_hook_rear_touch(uint16_t *packet) {
    uint32_t event = packet[4]; /* first contact phase at +8 */
    int overlay = g_ui_state.visible || g_ui_state.dialog_open;
    int suppress = overlay || (event != REAR_TOUCH_DOWN && s_touch_suppressed);
    s_touch_suppressed = (uint8_t)(suppress && event != REAR_TOUCH_UP);
    if (!suppress) {
        s_next_ui_touch_msg(packet);
        return;
    }

    uint32_t x = packet[0];
    uint32_t y = packet[1];
    s5_fw_ui_release_message(packet);
    /* Disable rear-LCD touch whenever LVF/EVF or HDMI is active (0x0B14BFC0 != 0 OR
     * active viewport != 960x640, e.g. 1024x768 EVF in both Auto eye-sensor & LVF-only modes)
     * so nose/cheek contact while viewing through the EVF can never trigger Luminol UI! */
    if (*(const volatile uint32_t *)(uintptr_t)0x0B14BFC0u != 0u ||
        (g_ui_diag.used_h > 0 && (g_ui_diag.used_w != 960 || g_ui_diag.used_h != 640))) {
        s_touch_down = 0u;
        s_touch_cur  = 0u;
        return;
    }
    uint16_t action = overlay ? ui_track_rear_touch(event, (int32_t)x, (int32_t)y) : 0u;
    if (event == REAR_TOUCH_DOWN || event == REAR_TOUCH_UP)
        s5_ui_diag_event("TOUC", event, (x << 16) | y, action);
}

static int ui_try_install_postboot1_hooks(void) {
#ifdef S5_HOST_TEST
    return 0;
#else
    /* 05_postboot1.bin (0x07267000) is DMA-loaded asynchronously from NAND after 03_program boots!
     * Wait until exact stock prologue 70b5 0446 (0x4604B570) appears in RAM — AND automatically
     * re-install if postboot1 DMA overwrites it later! */
    const uint32_t STOCK_PROLOGUE = 0x4604B570u; /* push {r4,r5,r6,lr}; mov r4, r0 */
    uint32_t w_str = *(const volatile uint32_t *)(uintptr_t)VA_OSD_GET_STR;
    uint32_t w_chr = *(const volatile uint32_t *)(uintptr_t)VA_OSD_GET_CHAR;
    int installed = 0;

    if (w_str == STOCK_PROLOGUE) {
        int was_hooked = (s_hk_osd_get_str != S5_HOOK_INVALID_ID);
        if (was_hooked) {
            (void)s5_hook_remove(s_hk_osd_get_str);
            s_hk_osd_get_str = S5_HOOK_INVALID_ID;
        }
        if (s5_hook_inline(VA_OSD_GET_STR, (void *)ui_hook_osd_get_str, &s_hk_osd_get_str, (void **)&s_next_osd_get_str) == S5_HOOK_OK) {
            installed++;
            if (was_hooked) {
                g_ui_state.pb1_heal_cnt++;
                s5_ui_diag_event("PB1H", 1u, g_ui_state.pb1_heal_cnt, w_str);
            }
        }
    }
    if (w_chr == STOCK_PROLOGUE) {
        int was_hooked = (s_hk_osd_get_char != S5_HOOK_INVALID_ID);
        if (was_hooked) {
            (void)s5_hook_remove(s_hk_osd_get_char);
            s_hk_osd_get_char = S5_HOOK_INVALID_ID;
        }
        if (s5_hook_inline(VA_OSD_GET_CHAR, (void *)ui_hook_osd_get_char, &s_hk_osd_get_char, (void **)&s_next_osd_get_char) == S5_HOOK_OK) {
            installed++;
            if (was_hooked) {
                g_ui_state.pb1_heal_cnt++;
                s5_ui_diag_event("PB1H", 2u, g_ui_state.pb1_heal_cnt, w_chr);
            }
        }
    }
    /* text_create_path sem-bracket hooks for the dedicated SC FDL ctx swap (same self-heal cadence) */
    installed += s5_ui_render_try_install_fdl_hooks();
    return installed;
#endif
}

static uint32_t ui_decode_phys_pkt(const uint32_t *pkt) {
    if (!pkt) return 0u;
    /* Official DC-S5 V2.9 bitmasks verified directly from 03_program.bin @ 0x06F10054..0x06F10278
     * and 0x0663EB5A:
     *   pkt[1] (+0x04 b0_trig) & pkt[2] (+0x08 b0_rep):
     *     bit0 (0x01)=KEY_LEFT, bit1 (0x02)=KEY_RIGHT, bit2 (0x04)=KEY_UP, bit3 (0x08)=KEY_DOWN,
     *     bit4 (0x10)=KEY_CENTER, bit5 (0x20)=KEY_PLAY, bit6 (0x40)=KEY_DISPLAY,
     *     bit7 (0x80)=KEY_DELETE/BACK, bit8 (0x100)=SHUTTER_HALF, bit9 (0x200)=SHUTTER_FULL,
     *     bit10 (0x400)=AF_ON, bit11 (0x800)=MOVIE, bit13 (0x2000)=KEY_Q_MENU, bit14 (0x4000)=LVF,
     *     bit17 (0x20000)=KEY_AF_MF, bit19 (0x80000)=FN1, bit20 (0x100000)=FN2,
     *     bit21 (0x200000)=KEY_FUNCTION_3 ([•] AF Mode), bit23 (0x800000)=ISO,
     *     bit24 (0x1000000)=WB, bit25 (0x2000000)=EXPOSE,
     *     bit26 (0x04000000)=CONTROL_DIAL_LEFT (CCW -> DIAL_L),
     *     bit27 (0x08000000)=CONTROL_DIAL_RIGHT (CW -> DIAL_R)
     *   pkt[5] (+0x14 b1_trig):
     *     bit0 (0x01)=Front Dial CW (DIAL_R), bit1 (0x02)=Front Dial CCW (DIAL_L),
     *     bit2 (0x04)=Rear Dial CCW (DIAL_L), bit3 (0x08)=Rear Dial CW (DIAL_R),
     *     bits 4,6 (0x50)=Grip Dial CCW (DIAL_L), bits 5,7 (0xA0)=Grip Dial CW (DIAL_R),
     *     bit12 (0x1000)=KEY_DELETE_LONG_PRESS, bit14 (0x4000)=BACK, bit21 (0x00200000)=KEY_SET
     *   pkt[9] (+0x24 b2_trig) & pkt[10] (+0x28 b2_rep) (Joystick + Grip):
     *     0x01|0x20=LEFT, 0x02|0x40=RIGHT, 0x04|0x80=UP, 0x08|0x100=DOWN, 0x10|0x200=CENTER */
    uint32_t b0_trig = pkt[1];
    uint32_t b0_rep  = pkt[2];
    uint32_t b1_trig = pkt[5];
    uint32_t b2_trig = pkt[9];
    uint32_t b2_rep  = pkt[10];
    uint32_t touch_ev = pkt[19]; /* +0x4C touch/remote softkey table (0x06F0FD8C: 0x840 = BACK) */
    uint32_t b0_nav  = b0_trig | b0_rep;
    uint32_t b2_nav  = b2_trig | b2_rep;

    /* Shutter takes highest priority so HUDs & Control Panel collapse & pass through immediately */
    if (b0_trig & 0x00000200u)                               return S5_UI_KEY_SHUTTER_FULL;
    if (b0_trig & 0x00000100u)                               return S5_UI_KEY_SHUTTER_HALF;
    if ((b0_nav & 0x00000004u) || (b2_nav & 0x00000084u))    return S5_UI_KEY_UP;
    if ((b0_nav & 0x00000008u) || (b2_nav & 0x00000108u))    return S5_UI_KEY_DOWN;
    if ((b0_nav & 0x00000001u) || (b2_nav & 0x00000021u))    return S5_UI_KEY_LEFT;
    if ((b0_nav & 0x00000002u) || (b2_nav & 0x00000042u))    return S5_UI_KEY_RIGHT;
    if ((b1_trig & 0x00000056u) || (b0_trig & 0x04000000u))  return S5_UI_KEY_DIAL_L;
    if ((b1_trig & 0x000000A9u) || (b0_trig & 0x08000000u))  return S5_UI_KEY_DIAL_R;
    if ((b0_trig & 0x00000010u) || (b2_trig & 0x00000210u) || (b1_trig & 0x00200000u)) return S5_UI_KEY_CENTER;
    if ((b0_trig & 0x00000080u) || (b1_trig & 0x00004000u) || (touch_ev & 0x00000840u))
                                                                                     return S5_UI_KEY_DELETE;
    if (b1_trig & 0x00001000u)                                                       return S5_UI_KEY_DELETE_LONG;
    if (b0_trig & 0x00220000u)                                                       return S5_UI_KEY_AF_MODE;
    if (b0_trig & 0x00080000u)                                                       return S5_UI_KEY_FN1;
    if (b0_trig & 0x00100000u)                                                       return S5_UI_KEY_FN2;
    if (b0_trig & 0x00000040u)                                                       return S5_UI_KEY_DISP;
    if (b0_trig & 0x00002000u)                                                       return S5_UI_KEY_Q_MENU;
    if (b0_trig & 0x00000020u)                                                       return S5_UI_KEY_PLAY;
    if (b0_trig & 0x00000400u)                                                       return S5_UI_KEY_AF_ON;
    if (b0_trig & 0x00000800u)                                                       return S5_UI_KEY_MOVIE;
    if (b0_trig & 0x00004000u)                                                       return S5_UI_KEY_LVF;
    if (b0_trig & 0x00800000u)                                                       return S5_UI_KEY_ISO;
    if (b0_trig & 0x01000000u)                                                       return S5_UI_KEY_WB;
    if (b0_trig & 0x02000000u)                                                       return S5_UI_KEY_EXPOSE;
    return 0u;
}

/* Weak hooks for DevLink postboot5 & Photo EXIF postboot3 self-healing */
__attribute__((weak)) void s5_devlink_poll_heal(void) {}
__attribute__((weak)) void s5_photo_poll_heal(void) {}

/* Entry #3: Physical key poll gate (0x06642F5C) — captures pkt=[sp+0x48] BEFORE 0x066BFD22/0x066ADCFC!
 * Drives L3 Live Ticker + postboot1/postboot3/postboot5 self-heal + hardware-proven direct button interception! */
static int __attribute__((used, noinline)) ui_hook_phys_gate_with_pkt(uint32_t *pkt) {
    s_poll_seq++;
    if ((s_poll_seq & 7u) == 0u) {
        (void)ui_try_install_postboot1_hooks();
        s5_devlink_poll_heal();
        s5_photo_poll_heal();
    }
    ui_drain_touch();
    (void)s5_ui_drain_injected_key();
    s5_ui_on_poll_tick(S5_UI_POLL_TICK_MS);

    if (s5_key_learn_is_active() && pkt) {
        if (s5_key_learn_try_capture(pkt)) {
            s_last_consumed_seq = s_poll_seq;
            s_hud_blocked_seq   = s_poll_seq;
            g_ui_state.blocked_phys_events++;
            return 1;
        }
    }

    if ((g_ui_state.visible || g_ui_state.dialog_open) && pkt) {
        /* Authentic Panasonic shooting priority: Half-Shutter (0x0100), Full-Shutter (0x0200),
         * or Movie Rec (0x0800) immediately closes Luminol and passes through to stock firmware
         * so the camera returns straight to Live View shooting! */
        if ((pkt[1] & 0x00000B00u) != 0u) {
            s5_ui_close(1);
            return s_next_phys_gate ? s_next_phys_gate() : 0;
        }
        /* KEY_LCD_EVF (pkt[1]/pkt[3] bit 14 = 0x4000, verified @ 0x06F100C0):
         * Pass press & release straight through to stock firmware WITHOUT closing Luminol
         * so the user can toggle Rear LCD <-> EVF while the Luminol menu is open. */
        if (((pkt[1] | pkt[3]) & 0x00004000u) != 0u) {
            s5_ui_invalidate();
            return s_next_phys_gate ? s_next_phys_gate() : 0;
        }
        g_ui_state.blocked_phys_events++;
        uint32_t key = ui_decode_phys_pkt(pkt);
        uint32_t any_ev = pkt[1] | pkt[2] | pkt[5] | pkt[9] | pkt[10] | pkt[19];
        /* Guard against phantom/residual SET/RIGHT press right after opening Luminol (never block Back or Shutter!) */
        if (s_open_guard_until_ms != 0u) {
            if (g_ui_state.now_ms < s_open_guard_until_ms) {
                if (any_ev == 0u) {
                    s_open_guard_until_ms = 0u; /* Key released -> clear guard immediately! */
                } else if (key == S5_UI_KEY_CENTER || key == S5_UI_KEY_SET || key == S5_UI_KEY_RIGHT) {
                    g_ui_state.blocked_phys_events++;
                    return 1;
                }
            } else {
                s_open_guard_until_ms = 0u;
            }
        }
        int shutter_passthru = 0;
        if (any_ev != 0u && s_last_consumed_seq != s_poll_seq) {
            uint8_t zb = s_focus_zone;
            if (key != 0u) {
                s_last_consumed_seq = s_poll_seq;
                (void)s5_ui_handle_key(key);
                if (ui_is_shutter_key(key))
                    shutter_passthru = 1;
            }
            uint32_t idx = (uint32_t)g_ui_diag.key_head % S5_UI_DIAG_MAX_KEYS;
            S5UiDiagKeyRec *kr = &g_ui_diag.keys[idx];
            kr->b0_trig     = pkt[1];
            kr->b0_rep      = pkt[2];
            kr->b1_trig     = pkt[5];
            kr->b2_trig     = pkt[9];
            kr->key         = (uint8_t)key;
            kr->zone_before = zb;
            kr->zone_after  = s_focus_zone;
            kr->l1_sel      = s_l1_sel;
            kr->l2_sel      = s_l2_sel;
            kr->cursor      = (uint8_t)s_nav[g_ui_state.nav_depth ? (g_ui_state.nav_depth - 1u) : 0u].cursor;
            kr->nav_depth   = g_ui_state.nav_depth;
            kr->has_l2      = 0u;
            g_ui_diag.key_head = (uint8_t)((g_ui_diag.key_head + 1u) % S5_UI_DIAG_MAX_KEYS);
            if (g_ui_diag.key_count < S5_UI_DIAG_MAX_KEYS) g_ui_diag.key_count++;
        }
        if (shutter_passthru)
            return s_next_phys_gate ? s_next_phys_gate() : 0; /* Pass shutter S1/S2 through so native menu exits too! */
        g_ui_state.blocked_phys_events++;
        return 1; /* 0x06642F60 (cbnz r0, 0x06642F82) skips native MAIN/REP/ALT! */
    }

    if (s5_key_has_active_hooks() && pkt && s_key_dispatched_seq != s_poll_seq) {
        s_key_dispatched_seq = s_poll_seq;
        s5_atomic_fetch_add_u32(&s_ui_cb_depth, 1u);
        s5_dmb_sy();
        int key_consumed = s5_key_dispatch_pkt(pkt);
        s5_dmb_sy();
        s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
        if (key_consumed) {
            s_last_consumed_seq = s_poll_seq;
            s_hud_blocked_seq = s_poll_seq;
            g_ui_state.blocked_phys_events++;
            return 1;
        }
    }

    if (s5_ui_has_active_huds() && pkt) {
        uint32_t key = ui_decode_phys_pkt(pkt);
        if (key != 0u && s_last_consumed_seq != s_poll_seq) {
            s_last_consumed_seq = s_poll_seq;
            if (s5_ui_handle_key(key)) {
                s_hud_blocked_seq = s_poll_seq;
                g_ui_state.blocked_phys_events++;
                return 1;
            }
        }
    }

    return s_next_phys_gate ? s_next_phys_gate() : 0;
}

__attribute__((naked)) static void ui_hook_phys_poll_gate(void) {
    __asm__ volatile(
        "add r0, sp, #0x48\n\t"
        "push {r4, lr}\n\t"
        "bl ui_hook_phys_gate_with_pkt\n\t"
        "pop {r4, pc}\n\t"
    );
}

/* Shared 4-way Pure-C Anti-Penetration handler for 0x0663EB5A / E87E / FE34 / E3A6 */
static int ui_intercept_phys_pkt(uint32_t *pkt) {
    if (s5_key_learn_is_active()) {
        if (pkt && s5_key_learn_try_capture(pkt)) {
            s_last_consumed_seq = s_poll_seq;
            s_hud_blocked_seq   = s_poll_seq;
        }
        g_ui_state.blocked_phys_events++;
        return 1;
    }
    if (!g_ui_state.visible && !g_ui_state.dialog_open &&
        !s5_ui_has_active_huds() && !s5_key_has_active_hooks())
        return 0;

    uint32_t key = ui_decode_phys_pkt(pkt);
    if (g_ui_state.visible || g_ui_state.dialog_open) {
        if (s_open_guard_until_ms != 0u && g_ui_state.now_ms < s_open_guard_until_ms) {
            if (key == S5_UI_KEY_CENTER || key == S5_UI_KEY_SET || key == S5_UI_KEY_RIGHT) {
                g_ui_state.blocked_phys_events++;
                return 1;
            }
        }
        if (ui_is_shutter_key(key) || (pkt[1] & 0x00000800u) != 0u) {
            if (s_last_consumed_seq != s_poll_seq) {
                s_last_consumed_seq = s_poll_seq;
                s5_ui_close(1);
            }
            return 0; /* Pass Shutter/Movie straight through to stock Live View exit */
        }
        if (((pkt[1] | pkt[3]) & 0x00004000u) != 0u) {
            s5_ui_invalidate();
            return 0; /* Pass KEY_LCD_EVF straight through without closing Luminol */
        }
        g_ui_state.blocked_phys_events++;
        if (key != 0u && s_last_consumed_seq != s_poll_seq) {
            s_last_consumed_seq = s_poll_seq;
            (void)s5_ui_handle_key(key);
        }
        return 1; /* Strict anti-penetration while Control Panel or Modal Dialog is open */
    }

    /* Core Physical Key & HUD anti-leak: block ALL 4 dispatchers in the same tick if consumed! */
    if (s_hud_blocked_seq == s_poll_seq)
        return 1;
    if (s5_key_has_active_hooks() && pkt && s_key_dispatched_seq != s_poll_seq) {
        s_key_dispatched_seq = s_poll_seq;
        s5_atomic_fetch_add_u32(&s_ui_cb_depth, 1u);
        s5_dmb_sy();
        int key_consumed = s5_key_dispatch_pkt(pkt);
        s5_dmb_sy();
        s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
        if (key_consumed) {
            s_last_consumed_seq = s_poll_seq;
            s_hud_blocked_seq = s_poll_seq;
            g_ui_state.blocked_phys_events++;
            return 1;
        }
    }
    if (key != 0u && s_last_consumed_seq != s_poll_seq) {
        s_last_consumed_seq = s_poll_seq;
        if (s5_ui_handle_key(key)) {
            s_hud_blocked_seq = s_poll_seq;
            g_ui_state.blocked_phys_events++;
            return 1;
        }
    }
    return 0;
}

static void ui_hook_phys_main(uint32_t *pkt) {
    if (ui_intercept_phys_pkt(pkt)) return;
    if (s_next_phys_main) s_next_phys_main(pkt);
}

static void ui_hook_phys_rep(uint32_t *pkt) {
    if (ui_intercept_phys_pkt(pkt)) return;
    if (s_next_phys_rep) s_next_phys_rep(pkt);
}

static void ui_hook_phys_alt(uint32_t *pkt) {
    if (ui_intercept_phys_pkt(pkt)) return;
    if (s_next_phys_alt) s_next_phys_alt(pkt);
}

static void ui_hook_phys_dial(uint32_t *pkt) {
    if (ui_intercept_phys_pkt(pkt)) return;
    if (s_next_phys_dial) s_next_phys_dial(pkt);
}

/* Entry #4A: eglDestroyContext (0x064C33EE) — invalidate cached VG handles if our owning context is destroyed!
 * Called during mode switches (0x0729311A/0x07299350) AND before sleep! */
static uint32_t ui_hook_egl_destroy_ctx(uint32_t dpy, uint32_t ctx) {
    s5_ui_on_egl_context_lost(dpy, ctx, 0);
    return s_next_egl_destroy_ctx ? s_next_egl_destroy_ctx(dpy, ctx) : 0u;
}

/* Entry #4B: eglTerminate (0x064C111C) — invalidate ALL GPU assets & cleanly dismiss open menu on sleep/GPU reset!
 * Called by 05_postboot1 @ 0x072ED5BA / 0x072ED5FE / 0x07396004 during Sleep and GPU memory switches. */
static uint32_t ui_hook_egl_terminate(uint32_t dpy) {
    s5_ui_on_egl_context_lost(dpy, 0u, 1);
    if (g_ui_state.visible || g_ui_state.dialog_open) {
        g_ui_state.visible     = 0u;
        g_ui_state.dialog_open = 0u;
        s_dialog.active        = 0u;
        s_dialog_ctx           = 0;
        s_dialog_cb            = 0;
        s_drawer.active        = 0u;
        s_help.active          = 0u;
    }
    return s_next_egl_terminate ? s_next_egl_terminate(dpy) : 0u;
}

/* Entry #4C: eglSwapBuffers (0x064C3CDA) — OpenVG overlay before native presentation */
static uint32_t ui_hook_egl_swap(uint32_t dpy, uint32_t surf) {
    if (g_ui_state.visible || g_ui_state.dialog_open || s5_ui_has_active_huds())
        s5_ui_render_overlay(dpy, surf);
    return s_next_egl_swap ? s_next_egl_swap(dpy, surf) : 0u;
}

/* Entry #5: Dynamic Menu String Lookup Hooks in 05_postboot1.bin (0x073636F2 & 0x073636AC)
 * Intercepts str_id == 0x084A ("在线使用手册" / "線上手冊" / "Online Manual") at runtime and returns
 * S5_DK.BIN .rodata UTF-16LE "Luminol" — ZERO 20_osdover.bin / 05_postboot1.bin NAND patch! */
static const uint16_t *ui_select_menu_title(void) {
    return k_menu_title_luminol;
}

static const uint16_t *ui_hook_osd_get_str(uint32_t str_id) {
    if (str_id == S5_OSD_STR_ID_ONLINE_MANUAL)
        return ui_select_menu_title();
    return s_next_osd_get_str ? s_next_osd_get_str(str_id) : 0;
}

static uint16_t ui_hook_osd_get_char(uint32_t str_id, uint32_t char_idx) {
    if (str_id == S5_OSD_STR_ID_ONLINE_MANUAL) {
        const uint16_t *s = ui_select_menu_title();
        uint32_t i = 0u;
        while (s[i] != 0u && i < char_idx) i++;
        return s[i];
    }
    return s_next_osd_get_char ? s_next_osd_get_char(str_id, char_idx) : 0u;
}
#endif

/* ========================= LIFECYCLE & ACCESSORS ========================= */

void s5_ui_init(void) {
    uint8_t *p;
    p = (uint8_t *)&g_ui_state; for (uint32_t i = 0u; i < sizeof(g_ui_state); ++i) p[i] = 0u;
    p = (uint8_t *)&g_ui_diag;  for (uint32_t i = 0u; i < sizeof(g_ui_diag); ++i)  p[i] = 0u;
    p = (uint8_t *)s_pages;     for (uint32_t i = 0u; i < sizeof(s_pages); ++i) p[i] = 0u;
    p = (uint8_t *)s_items;     for (uint32_t i = 0u; i < sizeof(s_items); ++i) p[i] = 0u;
    p = (uint8_t *)s_huds;      for (uint32_t i = 0u; i < sizeof(s_huds); ++i) p[i] = 0u;
    p = (uint8_t *)s_nav;       for (uint32_t i = 0u; i < sizeof(s_nav); ++i) p[i] = 0u;
    p = (uint8_t *)&s_dialog;   for (uint32_t i = 0u; i < sizeof(s_dialog); ++i) p[i] = 0u;
    p = (uint8_t *)&s_drawer;   for (uint32_t i = 0u; i < sizeof(s_drawer); ++i) p[i] = 0u;
    p = (uint8_t *)&s_help;     for (uint32_t i = 0u; i < sizeof(s_help); ++i)   p[i] = 0u;

    s_loading_owner = -1;
    s_last_commit_ms = 0u;
    s_ui_cb_depth = 0u;
#ifndef S5_HOST_TEST
    s_poll_seq = 1u;
    s_last_consumed_seq = 0u;
    s_key_dispatched_seq = 0u;
    s_hud_blocked_seq = 0u;
    s_touch_suppressed = 0u;
    s_touch_down = 0u;
    s_pending_touch = 0u;
    s_open_guard_until_ms = 0u;
    s_last_diag_flush_ms = 0u;
    s_last_hw_ms = 0u;
    s_last_hb_ms = 0u;
    s_hw_ms_init = 0u;
    s_hb_div     = 0u;
#endif
    s_toast_msg[0] = '\0';
    s_toast_expire_ms = 0u;
    s_dialog_ctx = 0;
    s_dialog_cb = 0;
    s_ui_theme = S5_UI_THEME_S5_SUBPAGE;
    s_focus_zone = S5_UI_FOCUS_L1;
    s_l1_sel = 0u;
    s_l1_scroll = 0u;
    s_l2_sel = 0u;
    s_l2_scroll = 0u;

    /* Slot 0: default legacy L1 tab (auto-hidden on L1 rail if unused!) */
    s_pages[0].used = 1u;
    s_pages[0].owner_slot = -1;
    s_pages[0].parent_page = -1;
    s_pages[0].level = S5_UI_PAGE_LEVEL_L1;
    s_pages[0].plugin_fourcc = S5_UI_FOURCC_SYS;
    s_pages[0].title = "Plugins";

    g_ui_state.magic = S5_UI_STATE_MAGIC;
    g_ui_state.page_count = 1u;
    g_ui_state.nav_depth = 1u;
    s_nav[0].page = S5_UI_PAGE_ROOT;
}

void s5_ui_install_egl_hook(void) {
#ifndef S5_HOST_TEST
    (void)s5_hook_inline(VA_EGL_SWAP_BUFFERS, (void *)ui_hook_egl_swap, &s_hk_egl_swap, (void **)&s_next_egl_swap);
#endif
}

void s5_ui_install_hooks(void) {
#ifndef S5_HOST_TEST
    (void)s5_hook_bl(VA_ONLINE_MANUAL_CALL, (void *)ui_hook_online_manual, &s_hk_online_manual, (void **)&s_next_online_manual);
    (void)s5_hook_bl(VA_SOFT_KEY_CALL,      (void *)ui_hook_soft_key,      &s_hk_soft_key,      (void **)&s_next_soft_key);
    (void)s5_hook_bl(VA_UI_HEARTBEAT_CALL,  (void *)ui_hook_heartbeat,     &s_hk_ui_heartbeat,  (void **)&s_next_ui_heartbeat);
    (void)s5_hook_bl(VA_PHYS_KEY_GATE_CALL, (void *)ui_hook_phys_poll_gate,&s_hk_phys_gate,     (void **)&s_next_phys_gate);
    (void)s5_hook_bl(VA_UI_TOUCH_MSG_CALL,  (void *)ui_hook_rear_touch,   &s_hk_ui_touch_msg,  (void **)&s_next_ui_touch_msg);
    (void)s5_hook_inline(VA_PHYS_DISPATCH_MAIN, (void *)ui_hook_phys_main, &s_hk_phys_main,     (void **)&s_next_phys_main);
    (void)s5_hook_inline(VA_PHYS_DISPATCH_REP,  (void *)ui_hook_phys_rep,  &s_hk_phys_rep,      (void **)&s_next_phys_rep);
    (void)s5_hook_inline(VA_PHYS_DISPATCH_ALT,  (void *)ui_hook_phys_alt,  &s_hk_phys_alt,      (void **)&s_next_phys_alt);
    (void)s5_hook_inline(VA_PHYS_DISPATCH_DIAL, (void *)ui_hook_phys_dial, &s_hk_phys_dial,     (void **)&s_next_phys_dial);
    (void)s5_hook_inline(VA_EGL_TERMINATE,      (void *)ui_hook_egl_terminate,   &s_hk_egl_terminate,   (void **)&s_next_egl_terminate);
    (void)s5_hook_inline(VA_EGL_DESTROY_CONTEXT,(void *)ui_hook_egl_destroy_ctx, &s_hk_egl_destroy_ctx, (void **)&s_next_egl_destroy_ctx);
    (void)ui_try_install_postboot1_hooks();
#endif
}

void s5_ui_shutdown(void) {
#ifndef S5_HOST_TEST
    s5_ui_render_shutdown();
#endif
    g_ui_state.visible = 0u;
    g_ui_state.dialog_open = 0u;
    s_dialog.active = 0u;
    s_dialog_ctx = 0;
    s_dialog_cb = 0;
    s_drawer.active = 0u;
    s_help.active = 0u;
    for (uint32_t h = 0u; h < S5_UI_MAX_HUDS; ++h) s_huds[h].visible = 0u;
}

const char *s5_ui_get_page_title(S5UiHandle page) {
    if (page < 0 || (uint32_t)page >= S5_UI_MAX_PAGES || !s_pages[page].used)
        return "";
    return s_pages[page].title ? s_pages[page].title : "";
}

uint32_t s5_ui_get_page_fourcc(S5UiHandle page) {
    if (page < 0 || (uint32_t)page >= S5_UI_MAX_PAGES || !s_pages[page].used)
        return 0u;
    return s_pages[page].plugin_fourcc;
}

uint8_t s5_ui_get_theme(void) {
    return s_ui_theme;
}

void s5_ui_set_theme(uint8_t theme) {
    if (theme == 2u) theme = S5_UI_THEME_MINIMAL; /* upgrade legacy KV value */
    s_ui_theme = (theme < S5_UI_THEME_COUNT) ? theme : S5_UI_THEME_S5_SUBPAGE;
    ui_sync_active_content_page(0);
}

int s5_ui_is_drawer_open(void) {
    return s_drawer.active ? 1 : 0;
}

const S5UiDrawerView *s5_ui_get_active_drawer(void) {
    return s_drawer.active ? &s_drawer : 0;
}

const S5UiHelpView *s5_ui_get_active_help(void) {
    return s_help.active ? &s_help : 0;
}

int s5_ui_current_has_help(void) {
    return ui_resolve_current_help(0, 0, 0);
}

S5UiHandle s5_ui_get_current_page(void) {
    ui_clamp_nav_top();
    return s_nav[g_ui_state.nav_depth - 1u].page;
}

void s5_ui_get_nav_view(uint32_t *out_cursor, uint32_t *out_scroll_top,
                        S5UiHandle *out_stack, uint32_t *out_depth) {
    ui_clamp_nav_top();
    S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
    if (out_cursor) *out_cursor = top->cursor;
    if (out_scroll_top) *out_scroll_top = top->scroll_top;
    if (out_depth) *out_depth = g_ui_state.nav_depth;
    if (out_stack) {
        for (uint32_t i = 0u; i < g_ui_state.nav_depth && i < S5_UI_NAV_DEPTH; ++i)
            out_stack[i] = s_nav[i].page;
    }
}

void s5_ui_get_rail_view(S5UiRailView *out_view) {
    if (!out_view) return;
    uint8_t *p = (uint8_t *)out_view;
    for (uint32_t i = 0u; i < sizeof(*out_view); ++i) p[i] = 0u;

    ui_sync_active_content_page(0);
    uint32_t l1_cnt = ui_collect_l1_tabs(out_view->l1_ids, S5_UI_MAX_PAGES);
    out_view->focus_zone = s_focus_zone;
    out_view->l1_count   = (uint8_t)l1_cnt;
    out_view->l1_sel     = s_l1_sel;
    out_view->l1_scroll  = s_l1_scroll;
    out_view->active_l1  = (l1_cnt > 0u) ? out_view->l1_ids[s_l1_sel] : S5_UI_INVALID_HANDLE;
    out_view->active_l2  = S5_UI_INVALID_HANDLE;

    if (out_view->active_l1 >= 0) {
        uint32_t l2_cnt = ui_collect_l2_tabs(out_view->active_l1, out_view->l2_ids, S5_UI_MAX_PAGES);
        if (l2_cnt > 0u) {
            out_view->has_l2    = 1u;
            out_view->l2_count  = (uint8_t)l2_cnt;
            out_view->l2_sel    = s_l2_sel;
            out_view->l2_scroll = s_l2_scroll;
            out_view->active_l2 = out_view->l2_ids[s_l2_sel];
        }
    }
}

const S5UiItemSpec *s5_ui_get_item_spec(S5UiHandle item) {
    if (item < 0 || (uint32_t)item >= S5_UI_MAX_ITEMS || !s_items[item].used)
        return 0;
    return &s_items[item].spec;
}

const char *s5_ui_get_active_toast(void) {
    if (!s_toast_msg[0]) return 0;
    ui_sync_clock_ms(0u);
    if (s_toast_expire_ms != 0u && (int32_t)(g_ui_state.now_ms - s_toast_expire_ms) >= 0) {
        s_toast_msg[0] = '\0';
        s_toast_expire_ms = 0u;
        return 0;
    }
    return s_toast_msg;
}

const S5UiDialogView *s5_ui_get_active_dialog(void) {
    return s_dialog.active ? &s_dialog : 0;
}

int s5_ui_has_active_huds(void) {
    for (uint32_t h = 0u; h < S5_UI_MAX_HUDS; ++h) {
        if (s_huds[h].used && s_huds[h].visible) return 1;
    }
    return 0;
}

void s5_ui_render_active_huds(int32_t surf_w, int32_t surf_h) {
    for (uint32_t h = 0u; h < S5_UI_MAX_HUDS; ++h) {
        if (s_huds[h].used && s_huds[h].visible && s_huds[h].spec.on_render)
            s_huds[h].spec.on_render(s_huds[h].spec.ctx, surf_w, surf_h);
    }
}
