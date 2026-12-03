/* Tier 1 Host-Native Unit Tests:
 *   1. Tail-Appended Chained Dynamic Hook Engine (Thumb16/32 Classifier, Chaining, Conflict, Firewall)
 *   2. Dynamic UI Framework (Registration, LIST.TXT order, Rollback, 3-level Nav, Pagination,
 *      L1/L2/L3 Dynamic Refresh + Dirty-Diff Suppression, TLV Config Save/Load & CRC Reject)
 */
#define S5_HOST_TEST 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "s5_sdk.h"
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"
#include "s5_devlink.h"
#include "common/s5_photo_cdu.h"
#include "common/s5_lv_lut.h"
#include "common/s5_smp_pool.h"

extern int s5_hook_test_thumb16_safe(uint16_t hw);
extern int s5_hook_test_thumb32_safe(uint16_t hw1, uint16_t hw2);

/* Mock Firmware Globals */
volatile uint8_t  s5_var_photo_style_mock = 0x0Bu;
volatile uint8_t  s5_var_lut_slot_mock = 0u;
volatile uint8_t  s5_var_va_lcd_en_mock = 0u;
volatile uint8_t  s5_var_va_hdmi_en_mock = 0u;
volatile uint32_t s5_var_lut_slot_ptrs_mock[8] = { 0 };
volatile uint16_t s5_var_drive_dial_adc_mock = 670u;
volatile uint32_t s5_var_focus_beep_len_mock = 4096u;
S5PluginLedger    g_plugin_ledger;

#define VSD_MAX_FILES 8u
#define VSD_FILE_CAP  32768u

typedef struct {
    int      used;
    char     path[64];
    uint8_t  data[VSD_FILE_CAP];
    uint32_t len;
} VsdFile;

static VsdFile  v_files[VSD_MAX_FILES];
static int      v_open_slot = -1;
static uint32_t v_open_pos  = 0u;
static int      v_sd_present = 1;
static uint32_t v_commit_calls = 0u;
static uint32_t v_mkdir_calls  = 0u;
static char     v_last_mkdir[64];

static void vsd_reset(void) {
    memset(v_files, 0, sizeof(v_files));
    v_open_slot = -1;
    v_open_pos = 0u;
    v_sd_present = 1;
    v_mkdir_calls = 0u;
    v_last_mkdir[0] = '\0';
}

static int vsd_find(const char *path) {
    for (uint32_t i = 0u; i < VSD_MAX_FILES; ++i) {
        if (v_files[i].used && strcmp(v_files[i].path, path) == 0)
            return (int)i;
    }
    return -1;
}

static int vsd_find_or_alloc(const char *path) {
    int idx = vsd_find(path);
    if (idx >= 0) return idx;
    for (uint32_t i = 0u; i < VSD_MAX_FILES; ++i) {
        if (!v_files[i].used) {
            v_files[i].used = 1;
            strncpy(v_files[i].path, path, sizeof(v_files[i].path) - 1u);
            v_files[i].path[sizeof(v_files[i].path) - 1u] = '\0';
            v_files[i].len = 0u;
            return (int)i;
        }
    }
    return -1;
}

uint32_t s5_fw_fs_parse_path(const char *p, uint32_t *d, const char **r, uint16_t *f) { *d = 1u; *r = p; *f = 0u; return 0u; }
uint32_t s5_fw_fs_open(uint32_t d, uint32_t *fd, const char *r, uint32_t m) {
    (void)d; assert(m != 0x0401u);
    if (!v_sd_present) return 0xA406u;
    int idx = vsd_find(r);
    if (m == S5_FS_MODE_READ) {
        if (idx < 0) return 0xA406u;
    } else if (m == S5_FS_MODE_CREATE) {
        if (idx >= 0) return 0xA405u;
        idx = vsd_find_or_alloc(r);
        assert(idx >= 0);
        v_files[idx].len = 0u;
    } else if (m == S5_FS_MODE_TRUNC) {
        idx = vsd_find_or_alloc(r);
        assert(idx >= 0);
        v_files[idx].len = 0u;
    } else {
        return 0xA403u;
    }
    v_open_slot = idx;
    v_open_pos = 0u;
    *fd = (uint32_t)(idx + 1);
    return 0u;
}
uint32_t s5_fw_fs_write(uint32_t fd, const void *b, uint32_t fl, uint32_t l, uint32_t z, uint32_t *st) {
    (void)fl; (void)z; assert(((uintptr_t)b & 31u) == 0u);
    int idx = (int)fd - 1;
    assert(idx >= 0 && idx < (int)VSD_MAX_FILES && v_files[idx].used);
    assert(v_open_pos + l <= VSD_FILE_CAP);
    memcpy(v_files[idx].data + v_open_pos, b, l);
    v_open_pos += l;
    if (v_open_pos > v_files[idx].len)
        v_files[idx].len = v_open_pos;
    st[0] = 0u; st[1] = l;
    return 0u;
}
uint32_t s5_fw_fs_read(uint32_t fd, void *b, uint32_t fl, uint32_t l, uint32_t z, uint32_t *st) {
    (void)fl; (void)z; assert(((uintptr_t)b & 31u) == 0u);
    int idx = (int)fd - 1;
    assert(idx >= 0 && idx < (int)VSD_MAX_FILES && v_files[idx].used);
    uint32_t rem = (v_open_pos < v_files[idx].len) ? (v_files[idx].len - v_open_pos) : 0u;
    uint32_t n = (l < rem) ? l : rem;
    if (n > 0u) memcpy(b, v_files[idx].data + v_open_pos, n);
    v_open_pos += n;
    st[0] = 0u; st[1] = n;
    return 0u;
}
uint32_t s5_fw_fs_seek(uint32_t fd, uint32_t offset, uint32_t whence) {
    int idx = (int)fd - 1;
    assert(idx >= 0 && idx < (int)VSD_MAX_FILES && v_files[idx].used);
    int32_t soff = (int32_t)offset;
    int64_t np = -1;
    int64_t flen = (int64_t)v_files[idx].len;
    if (whence == 1u) {        /* Panasonic SEEK_SET */
        if (soff < 0) return 0xA401u;
        np = (int64_t)soff;
    } else if (whence == 2u) { /* Panasonic SEEK_CUR */
        np = (int64_t)v_open_pos + (int64_t)soff;
    } else if (whence == 4u) { /* Panasonic SEEK_END */
        if (soff > 0) return 0xA401u;
        np = flen + (int64_t)soff;
    } else {
        return 0xA401u;
    }
    if (np < 0 || np > flen)
        return 0xA401u;
    v_open_pos = (uint32_t)np;
    return 0u;
}
int32_t s5_fw_fs_mkdir(const char *path) {
    v_mkdir_calls++;
    strncpy(v_last_mkdir, path ? path : "", sizeof(v_last_mkdir) - 1u);
    v_last_mkdir[sizeof(v_last_mkdir) - 1u] = '\0';
    return 0;
}
uint32_t s5_fw_fs_close(uint32_t fd, uint32_t fl) { (void)fd; (void)fl; v_open_slot = -1; return 0u; }

typedef struct {
    const char *pattern;
    uint16_t    flags;
    uint16_t    max_count;
    uint32_t    reserved;
    void       *cb;
    void       *cb_ctx;
} HostFindSpec;

static uint32_t v_find_close_calls = 0u;

uint32_t s5_fw_fs_find_first(uint32_t drv, void *spec_20b, uint32_t *out_handle,
                             void *out_entries, uint32_t *out_count,
                             void *reserved_zero, uint32_t *out_extra) {
    (void)drv; (void)out_entries; (void)reserved_zero;
    HostFindSpec *sp = (HostFindSpec *)spec_20b;
    assert(sp != NULL && sp->reserved == 0u && out_handle != NULL && out_count != NULL && out_extra != NULL);
    *out_handle = 0x55AA0001u;
    *out_extra  = 0u;
    *out_count  = 0u;
    if (!v_sd_present) return 0xA406u;

    size_t plen = strlen(sp->pattern);
    assert(plen >= 4u && plen <= 63u && sp->pattern[plen - 1u] == '*');
    size_t pfx_len = plen - 1u; /* e.g. "A:\\" or "A:\\MODS\\" */

    typedef int (*fw_cb_fn)(const uint8_t *raw128, const uintptr_t *info);
    fw_cb_fn cb = (fw_cb_fn)sp->cb;
    uintptr_t info[2] = { 0u, (uintptr_t)sp->cb_ctx };

    char seen_dirs[VSD_MAX_FILES][16];
    uint32_t seen_dir_cnt = 0u;
    uint32_t emitted = 0u;

    for (uint32_t i = 0u; i < VSD_MAX_FILES; ++i) {
        if (!v_files[i].used) continue;
        if (strncmp(v_files[i].path, sp->pattern, pfx_len) != 0) continue;
        const char *rest = v_files[i].path + pfx_len;
        const char *slash = strchr(rest, '\\');
        uint8_t raw[128];
        memset(raw, 0, sizeof(raw));
        if (slash != NULL) {
            size_t dlen = (size_t)(slash - rest);
            if (dlen == 0u || dlen >= 16u) continue;
            int dup = 0;
            for (uint32_t j = 0u; j < seen_dir_cnt; ++j) {
                if (strlen(seen_dirs[j]) == dlen && memcmp(seen_dirs[j], rest, dlen) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            memcpy(seen_dirs[seen_dir_cnt], rest, dlen);
            seen_dirs[seen_dir_cnt][dlen] = '\0';
            seen_dir_cnt++;
            memcpy(raw, rest, dlen < 12u ? dlen : 12u);
            size_t flen = pfx_len + dlen;
            if (flen > 63u) flen = 63u;
            memcpy(raw + 0x0Du, v_files[i].path, flen);
            raw[0x58u] = (uint8_t)S5_DIR_ATTR_DIR;
        } else {
            size_t blen = strlen(rest);
            memcpy(raw, rest, blen < 12u ? blen : 12u);
            size_t flen = strlen(v_files[i].path);
            if (flen > 63u) flen = 63u;
            memcpy(raw + 0x0Du, v_files[i].path, flen);
            uint32_t sz = v_files[i].len;
            raw[0x50u] = (uint8_t)(sz & 0xFFu);
            raw[0x51u] = (uint8_t)((sz >> 8) & 0xFFu);
            raw[0x52u] = (uint8_t)((sz >> 16) & 0xFFu);
            raw[0x53u] = (uint8_t)((sz >> 24) & 0xFFu);
            raw[0x58u] = (uint8_t)S5_DIR_ATTR_ARCHIVE;
        }
        /* Timestamp: 2026-12-01 02:03:04 */
        raw[0x5Cu] = (uint8_t)(2026u & 0xFFu); raw[0x5Du] = (uint8_t)(2026u >> 8);
        raw[0x5Eu] = 12u; raw[0x60u] = 1u; raw[0x62u] = 2u; raw[0x64u] = 3u; raw[0x66u] = 4u;
        emitted++;
        if (cb && cb(raw, info) == 0) break;
    }
    *out_count = emitted;
    return (emitted > 0u) ? 0u : 0xA508u;
}

uint32_t s5_fw_fs_find_close(uint32_t handle, uint32_t extra) {
    (void)handle; (void)extra;
    v_find_close_calls++;
    return 0u;
}
uint32_t s5_fw_egl_query_surface(uint32_t d, uint32_t s, uint32_t a, int32_t *v) { (void)d; (void)s; *v = (a == 0x3057u) ? 960 : 640; return 1u; }
void     s5_fw_vg_seti(uint32_t p, int32_t v) { (void)p; (void)v; }
int32_t  s5_fw_vg_geti(uint32_t p) { (void)p; return 1; }
void     s5_fw_vg_setfv(uint32_t p, int32_t c, const uint32_t *v) { (void)p; (void)c; (void)v; }
void     s5_fw_vg_clear(int32_t x, int32_t y, int32_t w, int32_t h) { (void)x; (void)y; (void)w; (void)h; }
void     s5_fw_commit_ui(void) { v_commit_calls++; }
void     s5_fw_key_dispatch(uint32_t *ev) { (void)ev; }
int      s5_fw_phys_key_gate(void) { return 0; }
int      s5_fw_lv_style_gate(uint32_t s) { return s == 0x0Bu; }
int32_t  s5_fw_rtos_dly_tsk(uint32_t ms) { (void)ms; return 0; }
void     s5_ui_render_overlay(uint32_t dpy, uint32_t surf) { (void)dpy; (void)surf; }

/* Real C function chain simulation for LIST.TXT tail-appended order */
typedef int (*chain_fn)(int v);
static char     g_trace[32];
static uint32_t g_trace_len = 0u;
static chain_fn s_next_a = 0, s_next_b = 0, s_next_c = 0;

static void trace_reset(void) { g_trace_len = 0u; g_trace[0] = '\0'; }
static void trace_add(char c) { g_trace[g_trace_len++] = c; g_trace[g_trace_len] = '\0'; }

static int fn_stock(int v) { trace_add('*'); return v + 100; }
static int fn_a(int v)     { trace_add('A'); return s_next_a(v + 1); }
static int fn_b(int v)     { trace_add('B'); return s_next_b(v + 2); }
static int fn_c(int v)     { trace_add('C'); return s_next_c(v + 4); }

/* UI Test Fixtures */
static int32_t m_toggle = 0;
static int32_t m_enum   = 0;
static int32_t m_int    = 20;
static int32_t m_live   = 42;
static int     m_vis    = 1;
static int     m_act    = 0;
static const char *const M_ENUM_LBLS[3] = { "OFF", "LUT1", "LUT2" };

static int32_t t_get_i32(void *ctx) { return *(int32_t *)ctx; }
static void    t_set_i32(void *ctx, int32_t v) { *(int32_t *)ctx = v; }
static int     t_is_vis(void *ctx) { return *(int *)ctx; }
static void    t_action(void *ctx) { (*(int *)ctx)++; }

static int32_t m_dlg_res = -99;
static void    t_dlg_cb(void *ctx, int32_t btn) { (void)ctx; m_dlg_res = btn; }

static void test_hook_engine(void) {
    assert(s5_hook_test_thumb16_safe(0xB510u) == 1);
    assert(s5_hook_test_thumb16_safe(0x4601u) == 1);
    assert(s5_hook_test_thumb16_safe(0x2000u) == 1);
    assert(s5_hook_test_thumb16_safe(0xB094u) == 1);
    assert(s5_hook_test_thumb16_safe(0xBF00u) == 1);
    assert(s5_hook_test_thumb16_safe(0x4955u) == 0);
    assert(s5_hook_test_thumb16_safe(0xA004u) == 0);
    assert(s5_hook_test_thumb16_safe(0xB1A0u) == 0);
    assert(s5_hook_test_thumb16_safe(0xD001u) == 0);
    assert(s5_hook_test_thumb16_safe(0xE002u) == 0);
    assert(s5_hook_test_thumb16_safe(0x4770u) == 0);
    assert(s5_hook_test_thumb16_safe(0xBF08u) == 0);
    assert(s5_hook_test_thumb16_safe(0xBD10u) == 0);

    assert(s5_hook_test_thumb32_safe(0xE92Du, 0x41F0u) == 1);
    assert(s5_hook_test_thumb32_safe(0xF000u, 0xF800u) == 0);
    assert(s5_hook_test_thumb32_safe(0xF000u, 0x9000u) == 0);
    assert(s5_hook_test_thumb32_safe(0xF8DFu, 0x1010u) == 0);
    assert(s5_hook_test_thumb32_safe(0xE8DFu, 0xF000u) == 0);
    assert(s5_hook_test_thumb32_safe(0xE8BDu, 0x81F0u) == 0);

    s5_hook_init();
    S5HookId id_a = -1, id_b = -1, id_c = -1, id_bad = -1;
    void *dummy_slot = 0;
    assert(s5_hook_inline(0x063C8BE2u, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_PROTECTED);
    assert(s5_hook_inline(0x070F8000u, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_PROTECTED);
    assert(s5_hook_inline(0x070FA000u, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_PROTECTED);

    s_next_a = fn_stock;
    assert(s5_hook_inline(0x064C3CDAu, (void *)fn_a, &id_a, (void **)&s_next_a) == S5_HOOK_OK);
    assert(s5_hook_inline(0x064C3CDAu, (void *)fn_b, &id_b, (void **)&s_next_b) == S5_HOOK_OK);
    assert(s5_hook_inline(0x064C3CDAu, (void *)fn_c, &id_c, (void **)&s_next_c) == S5_HOOK_OK);
    assert(s5_hook_site_count() == 1u && s5_hook_active_count() == 3u);
    assert(s5_hook_bl(0x064C3CDAu, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_inline(0x064C3CDCu, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_CONFLICT);

    trace_reset(); assert(fn_a(0) == 107); assert(strcmp(g_trace, "ABC*") == 0);
    assert(s5_hook_remove(id_b) == S5_HOOK_OK);
    trace_reset(); assert(fn_a(0) == 105); assert(strcmp(g_trace, "AC*") == 0);
    assert(s5_hook_remove(id_a) == S5_HOOK_OK);
    trace_reset(); assert(fn_c(0) == 104); assert(strcmp(g_trace, "C*") == 0);
    assert(s5_hook_remove(id_c) == S5_HOOK_OK);
    assert(s5_hook_site_count() == 0u && s5_hook_active_count() == 0u);

    /* Capacity & trampoline pool boundary test: fill all S5_HOOK_MAX_SITES (128) sites & S5_HOOK_MAX_NODES (256) nodes */
    static void *cap_next[S5_HOOK_MAX_NODES];
    S5HookId cap_id = S5_HOOK_INVALID_ID;
    const uint32_t cap_base = 0x06550000u; /* Safely outside all 49 protected regions */
    for (uint32_t i = 0u; i < S5_HOOK_MAX_SITES; ++i) {
        cap_next[i] = (void *)fn_stock;
        assert(s5_hook_inline(cap_base + i * 8u, (void *)fn_a, &cap_id, &cap_next[i]) == S5_HOOK_OK);
    }
    assert(s5_hook_site_count() == S5_HOOK_MAX_SITES && s5_hook_active_count() == S5_HOOK_MAX_SITES);
    assert(s5_hook_inline(cap_base + S5_HOOK_MAX_SITES * 8u, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_FULL);

    for (uint32_t i = 0u; i < S5_HOOK_MAX_NODES - S5_HOOK_MAX_SITES; ++i) {
        uint32_t site_i = i % S5_HOOK_MAX_SITES;
        uint32_t slot_i = S5_HOOK_MAX_SITES + i;
        cap_next[slot_i] = 0;
        assert(s5_hook_inline(cap_base + site_i * 8u, (void *)fn_b, &cap_id, &cap_next[slot_i]) == S5_HOOK_OK);
    }
    assert(s5_hook_site_count() == S5_HOOK_MAX_SITES && s5_hook_active_count() == S5_HOOK_MAX_NODES);
    assert(s5_hook_inline(cap_base, (void *)fn_c, &id_bad, &dummy_slot) == S5_HOOK_ERR_FULL);

    s5_hook_remove_all();
    assert(s5_hook_site_count() == 0u && s5_hook_active_count() == 0u);
    cap_next[0] = (void *)fn_stock;
    assert(s5_hook_inline(cap_base, (void *)fn_a, &cap_id, &cap_next[0]) == S5_HOOK_OK);
    assert(s5_hook_remove(cap_id) == S5_HOOK_OK);
    assert(s5_hook_site_count() == 0u && s5_hook_active_count() == 0u);
}

static int m_hud_open = 0;
static uint32_t m_hud_last_key = 0u;
static void t_hud_render(void *ctx, int32_t w, int32_t h) { (void)ctx; (void)w; (void)h; }
static int t_hud_on_key(void *ctx, uint32_t key) {
    (void)ctx;
    m_hud_last_key = key;
    if (!m_hud_open) {
        if (key == S5_UI_KEY_AF_MODE || key == S5_UI_KEY_DELETE || key == S5_UI_KEY_FN2) {
            m_hud_open = 1;
            return 1;
        }
        return 0;
    }
    if (key == S5_UI_KEY_DIAL_R) return 1;
    m_hud_open = 0;
    return 0; /* Half-shutter S1/S2 etc. collapse AND pass straight through! */
}

static void test_ui_framework(void) {
    vsd_reset();
    v_commit_calls = 0u;
    memset(&g_plugin_ledger, 0, sizeof(g_plugin_ledger));
    g_plugin_ledger.list_found   = 1u;
    g_plugin_ledger.listed_count = 2u;
    g_plugin_ledger.loaded_count = 2u;
    strcpy(g_plugin_ledger.records[0].name, "lut17.s5p");
    g_plugin_ledger.records[0].status       = S5_PLG_OK;
    g_plugin_ledger.records[0].payload_size = 1276u;
    g_plugin_ledger.records[0].bss_size     = 96u;
    g_plugin_ledger.records[0].load_base    = 0x07208000u;
    strcpy(g_plugin_ledger.records[1].name, "v_patch.s5p");
    g_plugin_ledger.records[1].status       = S5_PLG_OK;
    g_plugin_ledger.records[1].payload_size = 1192u;
    g_plugin_ledger.records[1].bss_size     = 28u;
    g_plugin_ledger.records[1].load_base    = 0x07208600u;

    s5_kv_init(0u);
    s5_ui_init();
    assert(g_ui_state.magic == S5_UI_STATE_MAGIC);
    assert(strcmp(s5_ui_get_page_title(S5_UI_PAGE_ROOT), "Plugins") == 0);

    /* 1. Register items under owner 0 & 1, plus failed owner 9 that MUST roll back cleanly */
    s5_ui_set_loading_owner(9);
    S5UiHandle bad_pg = s5_ui_create_page("BadPage", 0x44414239u);
    S5UiItemSpec bad_it = { .plugin_fourcc = 0x44414239u, .item_id = 1u, .kind = S5_UI_TOGGLE, .label = "BadItem" };
    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &bad_it) >= 0);
    assert(bad_pg > 0 && g_ui_state.page_count == 2u && g_ui_state.item_count == 1u);
    s5_ui_rollback_owner(9);
    assert(g_ui_state.page_count == 1u && g_ui_state.item_count == 0u);

    s5_ui_set_loading_owner(0);
    S5UiItemSpec it_tog = {
        .plugin_fourcc = 0x48504C41u, .item_id = 1u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "ToggleA", .ctx = &m_toggle, .get_val = t_get_i32, .set_val = t_set_i32,
        .help = "Toggle help",
    };
    S5UiItemSpec it_enum = {
        .plugin_fourcc = 0x48504C41u, .item_id = 2u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST, .label = "EnumA",
        .enum_labels = M_ENUM_LBLS, .enum_count = 3u,
        .ctx = &m_enum, .get_val = t_get_i32, .set_val = t_set_i32,
        .help = "Enum help",
    };
    S5UiHandle sub_pg = s5_ui_create_page("SubA", 0x48504C41u);
    S5UiItemSpec it_int = {
        .plugin_fourcc = 0x48504C41u, .item_id = 3u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "IntSub",
        .int_min = 0, .int_max = 100, .int_step = 5, .int_fast_step = 20, .int_unit = "%",
        .ctx = &m_int, .get_val = t_get_i32, .set_val = t_set_i32
    };
    S5UiItemSpec it_act = {
        .plugin_fourcc = 0x48504C41u, .item_id = 4u, .kind = S5_UI_ACTION,
        .label = "ActSub", .ctx = &m_act, .on_action = t_action
    };
    S5UiItemSpec it_sub = {
        .plugin_fourcc = 0x48504C41u, .item_id = 5u, .kind = S5_UI_SUBPAGE,
        .label = "SubA", .target_page = sub_pg
    };
    S5UiItemSpec it_live = {
        .plugin_fourcc = 0x41544542u, .item_id = 1u, .kind = S5_UI_INFO,
        .flags = S5_UI_FLAG_LIVE, .label = "LiveCounter", .refresh_ms = 100u,
        .ctx = &m_live, .get_val = t_get_i32
    };
    S5UiItemSpec it_cond = {
        .plugin_fourcc = 0x41544542u, .item_id = 2u, .kind = S5_UI_INFO,
        .label = "CondItem", .ctx = &m_vis, .is_visible = t_is_vis
    };

    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &it_tog) >= 0);
    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &it_enum) >= 0);
    assert(s5_ui_register_item(sub_pg, &it_int) >= 0);
    assert(s5_ui_register_item(sub_pg, &it_act) >= 0);
    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &it_sub) >= 0);
    s5_ui_set_loading_owner(1);
    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &it_live) >= 0);
    S5UiHandle h_cond = s5_ui_register_item(S5_UI_PAGE_ROOT, &it_cond);
    assert(h_cond >= 0);
    /* Register 3 extra items so legacy Slot 0 has 8 items -> verifies 7-row pagination (scroll_top=1)! */
    S5UiItemSpec it_p1 = { .plugin_fourcc = 0x41544542u, .item_id = 3u, .kind = S5_UI_INFO, .label = "Extra1" };
    S5UiItemSpec it_p2 = { .plugin_fourcc = 0x41544542u, .item_id = 4u, .kind = S5_UI_INFO, .label = "Extra2" };
    S5UiItemSpec it_p3 = { .plugin_fourcc = 0x41544542u, .item_id = 5u, .kind = S5_UI_INFO, .label = "Extra3" };
    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &it_p1) >= 0);
    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &it_p2) >= 0);
    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &it_p3) >= 0);

    s5_ui_finalize_boot(); /* Slot 0 has 8 items; built-in "全局设置" is its own L1 tab with L2 "插件列表"+"配置管理" */
    assert(s5_ui_collect_visible_items(S5_UI_PAGE_ROOT, 0, S5_UI_MAX_ITEMS) == 8u);

    /* 2. Dynamic is_visible() hiding & runtime unregister */
    m_vis = 0;
    assert(s5_ui_collect_visible_items(S5_UI_PAGE_ROOT, 0, S5_UI_MAX_ITEMS) == 7u);
    m_vis = 1;
    assert(s5_ui_collect_visible_items(S5_UI_PAGE_ROOT, 0, S5_UI_MAX_ITEMS) == 8u);

    /* 3. Open UI (default S5_SUBPAGE: starts at L1 module list), drill in, test Right-Side Drawer & 6-row scroll! */
    s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_is_open() == 1);
    S5UiRailView rv;
    s5_ui_get_rail_view(&rv);
    assert(rv.focus_zone == S5_UI_FOCUS_L1 && rv.l1_count == 4u);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* Enter Slot 0 ("插件功能") -> LIST */
    s5_ui_get_rail_view(&rv);
    assert(rv.focus_zone == S5_UI_FOCUS_LIST);

    /* ToggleA via Right-Side Option Drawer: SET opens drawer (sel=1 "关闭"), UP -> sel=0 ("开启"), SET confirms! */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);
    assert(s5_ui_is_drawer_open() == 1 && s5_ui_get_active_drawer()->kind == S5_UI_DRAWER_TOGGLE &&
           s5_ui_get_active_drawer()->sel == 1u);
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);
    assert(s5_ui_get_active_drawer()->sel == 0u);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);
    assert(s5_ui_is_drawer_open() == 0 && m_toggle == 1 && g_ui_state.cfg_status == S5_UI_CFG_DIRTY);

    /* Drawer cancel preserves the enum. Outside the drawer both dials move focus. */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* In S5_SUBPAGE, RIGHT opens drawer without mutating! */
    assert(s5_ui_is_drawer_open() == 1 && s5_ui_get_active_drawer()->kind == S5_UI_DRAWER_ENUM && m_enum == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* preview idx 1 in drawer */
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* cancel -> m_enum MUST remain 0! */
    assert(s5_ui_is_drawer_open() == 0 && m_enum == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_R) == 1);
    assert(m_enum == 0 && g_ui_state.nav_depth == 1u);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_L) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);
    assert(s5_ui_is_drawer_open() && s5_ui_get_active_drawer()->kind == S5_UI_DRAWER_ENUM);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_R) == 1);
    assert(m_enum == 0 && s5_ui_get_active_drawer()->sel == 1u);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1 && m_enum == 1);

    /* While DISP. help is on, both dial directions move focus without changing values. */
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(s5_ui_get_active_help() && strcmp(s5_ui_get_active_help()->title, "EnumA") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_L) == 1);
    assert(m_enum == 1);
    assert(s5_ui_get_active_help() && strcmp(s5_ui_get_active_help()->title, "ToggleA") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_R) == 1);
    assert(m_toggle == 1);
    assert(s5_ui_get_active_help() && strcmp(s5_ui_get_active_help()->title, "EnumA") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1); /* SubA has no help. */
    assert(!s5_ui_get_active_help());
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_L) == 1);
    assert(s5_ui_get_active_help() && strcmp(s5_ui_get_active_help()->title, "EnumA") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(!s5_ui_get_active_help());

    /* SubA subpage push/pop + INT drawer (live adjust + cancel restore + confirm) */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* RIGHT enters SubA subpage! */
    assert(g_ui_state.nav_depth == 2u && s5_ui_get_current_page() == sub_pg);
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* LEFT exits SubA back to Root! */
    assert(g_ui_state.nav_depth == 1u && s5_ui_get_current_page() == S5_UI_PAGE_ROOT);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* Push SubA again via SET */
    assert(g_ui_state.nav_depth == 2u && s5_ui_get_current_page() == sub_pg);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_R) == 1 && m_int == 20 && m_act == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_L) == 1 && m_int == 20 && m_act == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* Open IntSub right drawer (orig=20) */
    assert(s5_ui_is_drawer_open() == 1 && s5_ui_get_active_drawer()->kind == S5_UI_DRAWER_INT);
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);    /* live step 20 -> 25 */
    assert(m_int == 25);
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* cancel restores orig=20! */
    assert(s5_ui_is_drawer_open() == 0 && m_int == 20);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* open again, RIGHT fast_step 20 -> 40, SET confirms */
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1 && m_int == 40);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1 && s5_ui_is_drawer_open() == 0 && m_int == 40);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* ActSub */
    assert(m_act == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_Q_MENU) == 1); /* Pop back to Root */
    assert(g_ui_state.nav_depth == 1u && s5_ui_get_current_page() == S5_UI_PAGE_ROOT);

    /* Scroll down to item 7 (index 7 -> Page 2: scroll_top MUST snap to 6 with 6 rows/page in S5_SUBPAGE!) */
    for (int k = 0; k < 5; ++k) assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    uint32_t cur = 0u, stop = 0u, dep = 0u;
    s5_ui_get_nav_view(&cur, &stop, 0, &dep);
    assert(cur == 7u && stop == 6u && dep == 1u);

    /* 3b. Modal Dialog Popup (2-button confirm + key isolation + cancel) */
    m_dlg_res = -99;
    S5UiDialogSpec dlg = {
        .title = "Confirm", .message = "Line1\nLine2", .btn_left = "No", .btn_right = "Yes",
        .default_btn = 0u, .on_result = t_dlg_cb,
    };
    assert(s5_ui_show_dialog(&dlg) == 0);
    assert(s5_ui_is_dialog_open() == 1 && g_ui_state.dialog_open == 1u);
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* focus 0 -> 1 */
    assert(s5_ui_get_active_dialog()->focus_btn == 1u);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* confirm btn 1 */
    assert(s5_ui_is_dialog_open() == 0 && m_dlg_res == 1);
    /* Cursor underneath must NOT have moved during dialog! */
    s5_ui_get_nav_view(&cur, &stop, 0, &dep);
    assert(cur == 7u);
    assert(s5_ui_show_dialog(&dlg) == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_Q_MENU) == 1); /* cancel -> -1 */
    assert(s5_ui_is_dialog_open() == 0 && m_dlg_res == -1);

    /* 3c. Hierarchy & Theme Switching: LIST -> LEFT (L1) -> DOWN ("Plugin List") -> RIGHT (LIST) -> SET (Detail Dialog) -> LEFT -> DOWN ("按键映射") -> DOWN ("System Setup") */
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* LIST -> L1 (slot 0 tab) */
    s5_ui_get_rail_view(&rv);
    assert(rv.focus_zone == S5_UI_FOCUS_L1 && rv.l1_count == 4u && rv.has_l2 == 0u);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L1 -> "Plugin List" */
    s5_ui_get_rail_view(&rv);
    assert(rv.l1_sel == 1u && rv.has_l2 == 0u);
    assert(strcmp(s5_ui_get_page_title(rv.active_l1), "Plugin List") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L1 -> LIST (2 plugins!) */
    assert(s5_ui_collect_visible_items(s5_ui_get_current_page(), 0, S5_UI_MAX_ITEMS) == 2u);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* open lut17.s5p detail modal dialog */
    assert(s5_ui_is_dialog_open() == 1);
    assert(strcmp(s5_ui_get_active_dialog()->title, "lut17.s5p") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* dismiss detail dialog */
    assert(s5_ui_is_dialog_open() == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* LIST -> L1 ("Plugin List") */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L1 -> "按键映射" */
    s5_ui_get_rail_view(&rv);
    assert(strcmp(s5_ui_get_page_title(rv.active_l1), "按键映射") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L1 -> "System Setup" (4 items incl. persisted UI theme) */
    s5_ui_get_rail_view(&rv);
    assert(strcmp(s5_ui_get_page_title(rv.active_l1), "System Setup") == 0);
    assert(s5_ui_collect_visible_items(s5_ui_get_current_page(), 0, S5_UI_MAX_ITEMS) == 4u);
    assert(s5_ui_get_theme() == S5_UI_THEME_S5_SUBPAGE);
    assert(s5_ui_get_page_fourcc(rv.active_l1) == 0x53595335u); /* "5SYS" */
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L1 -> LIST (cursor=0: "UI Style") */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* Open Theme right drawer */
    assert(s5_ui_is_drawer_open() == 1 && s5_ui_get_active_drawer()->count == S5_UI_THEME_COUNT);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* select MINIMAL (1) */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* confirm -> MINIMAL */
    assert(s5_ui_is_drawer_open() == 0 && s5_ui_get_theme() == S5_UI_THEME_MINIMAL);
    /* In Minimal theme, DIAL_R/DIAL_L step cursor in LIST; SET steps enum back to S5_SUBPAGE */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1 && s5_ui_get_theme() == S5_UI_THEME_S5_SUBPAGE);
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* LIST -> L1 ("System Setup") */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);    /* L1 -> "按键映射" */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);    /* L1 -> "Plugin List" */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);    /* L1 -> slot 0 tab */
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L1 -> LIST (cursor=0, LiveCounter index 3 is visible!) */
    /* Snapshot LiveCounter hash once via initial 100ms tick before measuring 3 no-change skips */
    s5_ui_on_poll_tick(100u);
    g_ui_state.live_diff_redraws = 0u;
    g_ui_state.live_skipped_nochange = 0u;

    /* 4. L3 Live Ticker + FNV-1a Dirty-Diff Suppression! */
    /* LiveCounter (index 3) was already snapshotted as cursor passed it!
     * Advance 300ms with NO value change -> MUST skip all 3 ticks (0 extra commit_ui calls!) */
    uint32_t c_before = g_ui_state.total_commits;
    s5_ui_on_poll_tick(100u);
    s5_ui_on_poll_tick(100u);
    s5_ui_on_poll_tick(100u);
    assert(g_ui_state.live_skipped_nochange == 3u);
    assert(g_ui_state.live_diff_redraws == 0u);
    assert(g_ui_state.total_commits == c_before);

    /* Mutate live telemetry -> next 100ms tick MUST detect diff & commit_ui! */
    m_live = 99;
    s5_ui_on_poll_tick(100u);
    assert(g_ui_state.live_diff_redraws == 1u && g_ui_state.total_commits == c_before + 1u);

    /* 5. Unified KV Config Save, Reset, Cold Reload, & Corrupt Slot Rejection */
    s5_ui_set_theme(S5_UI_THEME_S5_SUBPAGE);
    s5_ui_open(sub_pg);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);
    assert(s5_ui_is_drawer_open());
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1 && m_int == 45);
    s5_ui_close(0); /* Shooting controls close the menu while the drawer is previewing. */
    assert(!s5_ui_is_open() && !s5_ui_is_drawer_open() && m_int == 40);
    s5_ui_set_theme(S5_UI_THEME_MINIMAL);
    s5_ui_mark_cfg_dirty();
    s5_ui_open(S5_UI_PAGE_ROOT);
    s5_ui_close(1);
    assert(g_ui_state.cfg_saved_records == 4u); /* ToggleA, EnumA, IntSub, UI Theme */
    int slot_a = vsd_find("A:\\S5_UD_A.BIN");
    assert(g_ui_state.cfg_status == S5_UI_CFG_SAVED && slot_a >= 0 && v_files[slot_a].len > 36u);
    m_toggle = 0; m_enum = 0; m_int = 0;
    s5_ui_set_theme(S5_UI_THEME_S5_SUBPAGE);
    s5_kv_init(0u);
    assert(s5_ui_cfg_load() == 4);
    assert(m_toggle == 1 && m_enum == 1 && m_int == 40 && s5_ui_get_theme() == S5_UI_THEME_MINIMAL &&
           g_ui_state.cfg_status == S5_UI_CFG_LOADED);

    /* Reset defaults MUST restore S5_UI_THEME_S5_SUBPAGE */
    s5_ui_reset_defaults();
    assert(s5_ui_get_theme() == S5_UI_THEME_S5_SUBPAGE);

    /* 1-bit tamper in the ONLY valid slot -> MUST reject cleanly and load 0 records! */
    v_files[slot_a].data[20] ^= 0x01u;
    s5_kv_init(0u);
    assert(g_kv_state.load_ok_slots == 0u && g_kv_state.entry_count == 0u);
    assert(s5_ui_cfg_load() == 0 && g_ui_state.cfg_status == S5_UI_CFG_DEFAULT);

    /* Runtime unregister */
    assert(s5_ui_unregister_item(h_cond) == 0);
    assert(s5_ui_collect_visible_items(S5_UI_PAGE_ROOT, 0, S5_UI_MAX_ITEMS) == 7u);

    /* Hardware-verified physical key bitmasks (0x06F10054: 0x04=UP, 0x08=DOWN, 0x01=LEFT, 0x02=RIGHT) */
    uint32_t pkt[16] = { 0 };
    pkt[1] = 0x04u; assert(s5_decode_phys_key(pkt) == S5_KEY_UP);
    pkt[1] = 0x08u; assert(s5_decode_phys_key(pkt) == S5_KEY_DOWN);
    pkt[1] = 0x01u; assert(s5_decode_phys_key(pkt) == S5_KEY_LEFT);
    pkt[1] = 0x02u; assert(s5_decode_phys_key(pkt) == S5_KEY_RIGHT);
    pkt[1] = 0x10u; assert(s5_decode_phys_key(pkt) == S5_KEY_CENTER);
    pkt[1] = 0x2000u; assert(s5_decode_phys_key(pkt) == S5_KEY_BACK);

    /* Diagnostic event ring capture & wrap-around */
    g_ui_diag.evt_count = 0u;
    g_ui_diag.evt_head  = 0u;
    g_ui_diag.need_flush = 0u;
    for (uint32_t i = 0u; i < S5_UI_DIAG_MAX_EVTS + 5u; ++i)
        s5_ui_diag_event("VGER", 0x00041000u + i, 0xCAFE0001u, i);
    assert(g_ui_diag.evt_count == S5_UI_DIAG_MAX_EVTS);
    assert(g_ui_diag.evt_head == 5u);
    assert(g_ui_diag.need_flush == 1u);
    assert(g_ui_diag.events[4].c == S5_UI_DIAG_MAX_EVTS + 4u);

    /* Close Control Panel via S5_UI_KEY_DELETE / DELETE_LONG / SHUTTER_HALF (and dismiss Modal Dialog on SHUTTER_HALF) */
    if (!s5_ui_is_open()) s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_is_open() == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_DELETE) == 1 && s5_ui_is_open() == 0);

    s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_is_open() == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_DELETE_LONG) == 1 && s5_ui_is_open() == 0);

    s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_is_open() == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SHUTTER_HALF) == 1 && s5_ui_is_open() == 0);

    m_dlg_res = -99;
    s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_show_dialog(&dlg) == 0 && s5_ui_is_dialog_open() == 1 && s5_ui_is_open() == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SHUTTER_HALF) == 1 && m_dlg_res == -1 &&
           s5_ui_is_dialog_open() == 0 && s5_ui_is_open() == 0);

    /* Verify HUD key routing (AF_MODE / DELETE / FN2 / Half-Shutter S1) */
    m_hud_open = 0;
    m_hud_last_key = 0u;
    S5UiHudSpec hs = {
        .plugin_fourcc = 0x48504C41u, .name = "HOST_HUD",
        .refresh_ms = 0u, .ctx = 0, .on_render = t_hud_render, .on_key = t_hud_on_key,
    };
    S5UiHandle hh = s5_ui_register_hud(&hs);
    assert(hh >= 0 && s5_ui_set_hud_visible(hh, 1) == 0 && s5_ui_has_active_huds() == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SHUTTER_HALF) == 0 && m_hud_open == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_AF_MODE) == 1 && m_hud_open == 1 && m_hud_last_key == S5_UI_KEY_AF_MODE);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_R) == 1 && m_hud_open == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SHUTTER_HALF) == 0 && m_hud_open == 0 && m_hud_last_key == S5_UI_KEY_SHUTTER_HALF);
    assert(s5_ui_handle_key(S5_UI_KEY_FN2) == 1 && m_hud_open == 1);
    assert(s5_ui_set_hud_visible(hh, 0) == 0);
}

static int buf_contains_ascii(const uint8_t *buf, uint32_t len, const char *needle) {
    uint32_t nlen = (uint32_t)strlen(needle);
    if (nlen == 0u || nlen > len) return 0;
    for (uint32_t i = 0u; i + nlen <= len; ++i) {
        if (memcmp(buf + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static void test_kv_service(void) {
    vsd_reset();
    s5_kv_init(0u);
    assert(g_kv_state.magic == S5_KV_STATE_MAGIC && g_kv_state.initialized == 1u);

    /* Calling kv_open_self outside plugin init MUST fail; reserved __* names rejected */
    assert(s5_kv_open_self() == S5_KV_INVALID_HANDLE);
    s5_kv_set_loading_owner("__core__");
    assert(s5_kv_open_self() == S5_KV_INVALID_HANDLE);

    /* Open scoped handles for lut17, v_patch, and system __core__ */
    s5_kv_set_loading_owner("LUT17.S5P");
    S5KvHandle ha = s5_kv_open_self();
    assert(ha >= 0 && strcmp(s5_kv_mod_name(ha), "lut17") == 0);
    s5_kv_set_loading_owner(0);

    s5_kv_set_loading_owner("v_patch.s5p");
    S5KvHandle hb = s5_kv_open_self();
    assert(hb >= 0 && hb != ha && strcmp(s5_kv_mod_name(hb), "v_patch") == 0);
    s5_kv_set_loading_owner(0);

    S5KvHandle hsys = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    assert(hsys >= 0 && strcmp(s5_kv_mod_name(hsys), "__core__") == 0);

    /* All 5 types + isolation + type check + resize compaction */
    const uint8_t blob_in[12] = { 0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4, 5, 6, 7, 8 };
    assert(s5_kv_set_i32(ha, "k_i32", -98765) == S5_KV_OK);
    assert(s5_kv_set_u32(ha, "k_u32", 0xCAFEBABEu) == S5_KV_OK);
    assert(s5_kv_set_i64(ha, "k_i64", (int64_t)0x0102030405060708LL) == S5_KV_OK);
    assert(s5_kv_set_str(ha, "k_str", "hello_s5") == S5_KV_OK);
    assert(s5_kv_set_blob(ha, "k_blob", blob_in, sizeof(blob_in)) == S5_KV_OK);

    /* Same key in v_patch MUST be isolated from lut17 */
    assert(s5_kv_set_i32(hb, "k_i32", 42) == S5_KV_OK);
    assert(s5_kv_set_str(hb, "secret", "vpatch_only_payload") == S5_KV_OK);
    assert(s5_kv_set_i32(hsys, "sys_flag", 7) == S5_KV_OK);

    /* Overwrite string with longer & shorter strings to exercise pool compaction */
    assert(s5_kv_set_str(ha, "k_str", "longer_string_for_compaction_test") == S5_KV_OK);
    assert(s5_kv_set_str(ha, "k_str", "short_ok") == S5_KV_OK);

    /* Type mismatch & buffer-too-small checks */
    uint32_t tmp_u32 = 0u;
    assert(s5_kv_get_u32(ha, "k_i32", &tmp_u32) == S5_KV_ERR_TYPE);
    char tiny[4];
    uint32_t slen = 0u;
    assert(s5_kv_get_str(ha, "k_str", tiny, sizeof(tiny), &slen) == S5_KV_ERR_BUF_SMALL && slen == 8u);

    /* Per-mod quota enforcement (4 KB cap) MUST reject overflow without corrupting existing keys */
    uint8_t big_blk[1024];
    memset(big_blk, 0xA5, sizeof(big_blk));
    assert(s5_kv_set_blob(hb, "q1", big_blk, 1024u) == S5_KV_OK);
    assert(s5_kv_set_blob(hb, "q2", big_blk, 1024u) == S5_KV_OK);
    assert(s5_kv_set_blob(hb, "q3", big_blk, 1024u) == S5_KV_OK);
    assert(s5_kv_set_blob(hb, "q4", big_blk, 1024u) == S5_KV_ERR_FULL); /* already > 0 + 3072 + 1024 > 4096 */
    assert(s5_kv_del(hb, "q1") == S5_KV_OK);
    assert(s5_kv_del(hb, "q2") == S5_KV_OK);
    assert(s5_kv_del(hb, "q3") == S5_KV_OK);

    /* Flush #1 -> Slot A (gen=1); Mutate & Flush #2 -> Slot B (gen=2) */
    assert(s5_kv_flush() == S5_KV_OK && g_kv_state.active_slot == 1u && g_kv_state.generation == 1u);
    assert(s5_kv_set_i32(ha, "k_i32", 555) == S5_KV_OK);
    assert(s5_kv_flush() == S5_KV_OK && g_kv_state.active_slot == 2u && g_kv_state.generation == 2u);

    /* Cold reboot: MUST pick Slot B (gen=2, k_i32=555) */
    s5_kv_init(0u);
    assert(g_kv_state.generation == 2u && g_kv_state.active_slot == 2u && g_kv_state.load_ok_slots == 3u);
    ha = s5_kv_open_internal("lut17.s5p", 0u);
    int32_t v_i32 = 0; uint32_t v_u32 = 0u; int64_t v_i64 = 0;
    char v_str[32]; uint8_t v_blob[16]; uint32_t blen = 0u;
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == 555);
    assert(s5_kv_get_u32(ha, "k_u32", &v_u32) == S5_KV_OK && v_u32 == 0xCAFEBABEu);
    assert(s5_kv_get_i64(ha, "k_i64", &v_i64) == S5_KV_OK && v_i64 == (int64_t)0x0102030405060708LL);
    assert(s5_kv_get_str(ha, "k_str", v_str, sizeof(v_str), 0) == S5_KV_OK && strcmp(v_str, "short_ok") == 0);
    assert(s5_kv_get_blob(ha, "k_blob", v_blob, sizeof(v_blob), &blen) == S5_KV_OK &&
           blen == sizeof(blob_in) && memcmp(v_blob, blob_in, sizeof(blob_in)) == 0);

    /* Power-loss test: 1-bit tamper in newer Slot B -> MUST fall back cleanly to intact Slot A (gen=1, k_i32=-98765)! */
    int idx_b = vsd_find("A:\\S5_UD_B.BIN");
    assert(idx_b >= 0);
    v_files[idx_b].data[24] ^= 0x80u;
    s5_kv_init(0u);
    assert(g_kv_state.generation == 1u && g_kv_state.active_slot == 1u && g_kv_state.load_ok_slots == 1u);
    ha = s5_kv_open_internal("lut17", 0u);
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == -98765);

    /* Strategy A Prune: Disable v_patch (only lut17 in LIST.TXT) -> v_patch scrubbed from RAM AND BOTH A/B slots! */
    const char *enabled_only_a[1] = { "lut17.s5p" };
    assert(s5_kv_prune_disabled(enabled_only_a, 1u) == 1);
    assert(g_kv_state.pruned_mods == 1u && g_kv_state.pruned_entries == 2u);

    int idx_a = vsd_find("A:\\S5_UD_A.BIN");
    idx_b = vsd_find("A:\\S5_UD_B.BIN");
    assert(idx_a >= 0 && idx_b >= 0);
    assert(!buf_contains_ascii(v_files[idx_a].data, v_files[idx_a].len, "v_patch"));
    assert(!buf_contains_ascii(v_files[idx_a].data, v_files[idx_a].len, "vpatch_only_payload"));
    assert(!buf_contains_ascii(v_files[idx_b].data, v_files[idx_b].len, "v_patch"));
    assert(!buf_contains_ascii(v_files[idx_b].data, v_files[idx_b].len, "vpatch_only_payload"));

    /* Cold reboot after prune: lut17 & __core__ intact; re-opening v_patch is completely empty! */
    s5_kv_init(0u);
    assert(g_kv_state.load_ok_slots == 3u);
    ha   = s5_kv_open_internal("lut17", 0u);
    hb   = s5_kv_open_internal("v_patch", 0u);
    hsys = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == -98765);
    assert(s5_kv_get_i32(hsys, "sys_flag", &v_i32) == S5_KV_OK && v_i32 == 7);
    assert(s5_kv_get_i32(hb, "k_i32", &v_i32) == S5_KV_ERR_NOT_FOUND);
    assert(s5_kv_get_str(hb, "secret", v_str, sizeof(v_str), 0) == S5_KV_ERR_NOT_FOUND);
}

/* Mock Plugin Manager hooks for host DevLink transport tests (full ARMv7 .s5p hot-reload tested in L2 QEMU!) */
static char     v_dl_last_push_name[32];
static uint32_t v_dl_last_push_len = 0u;
static uint8_t  v_dl_last_push_head[8];
static char     v_dl_last_unload_name[32];
static int      v_dl_push_rc = 0;

int s5_plugin_hot_load(const char *name, const uint8_t *s5p_buf, uint32_t s5p_len,
                       uint32_t *out_slot, uint32_t *out_load_base, int32_t *out_init_rc) {
    strncpy(v_dl_last_push_name, name, sizeof(v_dl_last_push_name) - 1u);
    v_dl_last_push_name[sizeof(v_dl_last_push_name) - 1u] = '\0';
    v_dl_last_push_len = s5p_len;
    uint32_t cpy = (s5p_len < sizeof(v_dl_last_push_head)) ? s5p_len : (uint32_t)sizeof(v_dl_last_push_head);
    memcpy(v_dl_last_push_head, s5p_buf, cpy);
    if (out_slot) *out_slot = 2u;
    if (out_load_base) *out_load_base = 0x07140000u;
    if (out_init_rc) *out_init_rc = 0;
    return v_dl_push_rc;
}

int s5_plugin_unload(const char *name) {
    strncpy(v_dl_last_unload_name, name, sizeof(v_dl_last_unload_name) - 1u);
    v_dl_last_unload_name[sizeof(v_dl_last_unload_name) - 1u] = '\0';
    return (strcmp(name, "missing.s5p") == 0) ? S5_ERR_INVAL : S5_OK;
}

uint32_t s5_plugin_arena_free_bytes(void) { return 524288u; }

static S5PtpHdr v_ptp_cmd;
static S5PtpHdr v_ptp_resp;
static uint8_t  v_ptp_stage[4096];
static uint8_t  v_ptp_tx_buf[4096];
static uint32_t v_ptp_tx_len = 0u;
static uint32_t v_ptp_resp_cnt = 0u;
static uint32_t v_ptp_arm_cnt = 0u;
static uint32_t v_ptp_fwd_cnt = 0u;

static void *mock_get_tx(void) { return v_ptp_tx_buf; }
static void  mock_send_data(void *buf, uint32_t len) { (void)buf; v_ptp_tx_len = len; }
static void  mock_send_resp(void *buf) { (void)buf; v_ptp_resp_cnt++; }
static void  mock_arm_out(void) { v_ptp_arm_cnt++; }
static void  mock_fwd_stock(S5PtpMsg *m) { (void)m; v_ptp_fwd_cnt++; }

static void dl_send_cmd(uint16_t op, uint32_t tid, uint32_t p0, uint32_t p1, uint32_t p2) {
    memset(&v_ptp_cmd, 0, sizeof(v_ptp_cmd));
    v_ptp_cmd.length   = 24u;
    v_ptp_cmd.type     = 1u;
    v_ptp_cmd.opcode   = op;
    v_ptp_cmd.trans_id = tid;
    v_ptp_cmd.param[0] = p0;
    v_ptp_cmd.param[1] = p1;
    v_ptp_cmd.param[2] = p2;
    S5PtpMsg m = { 0u, 0u, S5_PTP_MSG_CMD, 0, 4u };
    s5_devlink_handle_msg(&m);
}

static void dl_complete_data_in(void) {
    S5PtpRxInfo done = { 1u, {0, 0, 0}, 0u, 0u };
    S5PtpMsg m = { 0u, 0u, S5_PTP_MSG_DATA_DONE, &done, 4u };
    s5_devlink_handle_msg(&m);
}

static void dl_complete_resp(void) {
    S5PtpMsg m = { 0u, 0u, S5_PTP_MSG_RESP_DONE, 0, 4u };
    s5_devlink_handle_msg(&m);
}

static void test_devlink_and_ownership(void) {
    /* 1. Owner-tracked hook removal: slot 1 removed without touching core (-1) or slot 0 */
    s5_hook_init();
    S5HookId id_core = -1, id_p0 = -1, id_p1 = -1;
    void *n_core = (void *)0x1111u, *n_p0 = (void *)0x2222u, *n_p1 = (void *)0x3333u;
    s5_hook_set_loading_owner(-1);
    assert(s5_hook_bl(0x064759C6u, (void *)0x07100101u, &id_core, &n_core) == S5_HOOK_OK);
    s5_hook_set_loading_owner(0);
    assert(s5_hook_bl(0x064759C6u, (void *)0x07100201u, &id_p0, &n_p0) == S5_HOOK_OK);
    s5_hook_set_loading_owner(1);
    assert(s5_hook_bl(0x064759C6u, (void *)0x07100301u, &id_p1, &n_p1) == S5_HOOK_OK);
    s5_hook_set_loading_owner(-1);
    assert(s5_hook_active_count() == 3u);
    assert(s5_hook_remove_owner(1) == 1u);
    assert(s5_hook_active_count() == 2u);
    assert(s5_hook_remove_owner(0) == 1u);
    assert(s5_hook_active_count() == 1u);
    s5_hook_remove_all();

    /* 2. Persistent ring log linearization */
    s5_log_str("[test] line1\n");
    s5_log_str("[test] line2\n");
    char log_out[256];
    uint32_t seq = 0u;
    uint32_t ln = s5_log_read_linear(log_out, sizeof(log_out) - 1u, &seq);
    log_out[ln] = '\0';
    assert(seq >= 2u && strstr(log_out, "[test] line2") != 0);

    /* 3. UI synthetic key injection */
    s5_ui_init();
    s5_ui_finalize_boot();
    assert(!s5_ui_is_open());
    s5_ui_inject_key(S5_UI_KEY_OPEN_PANEL);
    assert(s5_ui_drain_injected_key() == 1 && s5_ui_is_open());
    s5_ui_inject_key(S5_UI_KEY_CLOSE_PANEL);
    assert(s5_ui_drain_injected_key() == 1 && !s5_ui_is_open());

    /* 4. DevLink USB PTP state machine */
    vsd_reset();
    memset(&g_plugin_ledger, 0, sizeof(g_plugin_ledger));
    g_plugin_ledger.magic = 0x474C5053u;
    S5DevLinkTransport tr = {
        .cmd_hdr      = &v_ptp_cmd,
        .resp_hdr     = &v_ptp_resp,
        .stage_buf    = v_ptp_stage,
        .stage_cap    = (uint32_t)sizeof(v_ptp_stage),
        .get_tx_buf   = mock_get_tx,
        .send_data_in = mock_send_data,
        .send_resp    = mock_send_resp,
        .arm_data_out = mock_arm_out,
        .fwd_stock    = mock_fwd_stock,
    };
    s5_devlink_init();
    s5_devlink_set_transport(&tr);

    /* Non-DevLink standard PTP opcode 0x1001 MUST pass directly to stock */
    v_ptp_fwd_cnt = 0u;
    dl_send_cmd(0x1001u, 1u, 0u, 0u, 0u);
    assert(v_ptp_fwd_cnt == 1u);

    /* PING (0x9D01) */
    v_ptp_tx_len = 0u; v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_PING, 2u, 0u, 0u, 0u);
    assert(v_ptp_tx_len == 12u + sizeof(S5DevLinkInfo));
    S5DevLinkInfo info;
    memcpy(&info, v_ptp_tx_buf + 12u, sizeof(info));
    assert(info.magic == S5_DEVLINK_MAGIC && info.version == S5_DEVLINK_VERSION && info.arena_free_bytes == 524288u);
    dl_complete_data_in();
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK && v_ptp_resp.trans_id == 2u);
    dl_complete_resp();
    assert(v_ptp_fwd_cnt == 2u); /* 0x0009C05B forwarded to stock for Bulk-OUT re-arm */

    /* MEM_READ (0x9D04) MUST reject MMIO 0x70021000 */
    v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_MEM_READ, 3u, 0x70021000u, 64u, 0u);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_INVALID_PARAM);
    dl_complete_resp();

    /* PUSH_PLUGIN (0x9D05) across 2 USB Bulk-OUT chunks! */
    v_ptp_arm_cnt = 0u; v_ptp_resp_cnt = 0u; v_dl_push_rc = 0;
    dl_send_cmd(S5_PTP_OP_PUSH_PLUGIN, 4u, 0u, 44u, 0u);
    assert(v_ptp_arm_cnt == 1u);
    uint8_t chunk0[32];
    memset(chunk0, 0, sizeof(chunk0));
    uint32_t clen = 12u + 32u + 8u;
    uint16_t ctype = 2u, cop = S5_PTP_OP_PUSH_PLUGIN;
    uint32_t ctid = 4u;
    memcpy(chunk0 + 0, &clen, 4u);
    memcpy(chunk0 + 4, &ctype, 2u);
    memcpy(chunk0 + 6, &cop, 2u);
    memcpy(chunk0 + 8, &ctid, 4u);
    memcpy(chunk0 + 12, "demo.s5p", 8u);
    S5PtpRxInfo rx0 = { 0u, {0, 0, 0}, (uintptr_t)chunk0, 32u };
    S5PtpMsg m0 = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx0, 4u };
    s5_devlink_handle_msg(&m0);
    assert(v_ptp_arm_cnt == 2u && v_ptp_resp_cnt == 0u);

    uint8_t chunk1[20];
    memset(chunk1, 0, sizeof(chunk1));
    memcpy(chunk1 + 12, "S5P1DATA", 8u);
    S5PtpRxInfo rx1 = { 1u, {0, 0, 0}, (uintptr_t)chunk1, 20u };
    S5PtpMsg m1 = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx1, 4u };
    s5_devlink_handle_msg(&m1);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK);
    assert(strcmp(v_dl_last_push_name, "demo.s5p") == 0);
    assert(v_dl_last_push_len == 8u && memcmp(v_dl_last_push_head, "S5P1DATA", 8u) == 0);
    dl_complete_resp();

    /* FILE_WRITE (0x9D09) MUST block MC801E.UPD, and allow A:\HELLO.TXT + FILE_READ roundtrip */
    uint8_t fw_pkt[12 + 64 + 5];
    memset(fw_pkt, 0, sizeof(fw_pkt));
    clen = sizeof(fw_pkt); cop = S5_PTP_OP_FILE_WRITE; ctid = 5u;
    memcpy(fw_pkt + 0, &clen, 4u); memcpy(fw_pkt + 4, &ctype, 2u);
    memcpy(fw_pkt + 6, &cop, 2u);  memcpy(fw_pkt + 8, &ctid, 4u);
    memcpy(fw_pkt + 12, "A:\\MC801E.UPD", 13u);
    memcpy(fw_pkt + 12 + 64, "NOPE!", 5u);
    v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_FILE_WRITE, 5u, 69u, 0u, 0u);
    S5PtpRxInfo rx_bad = { 1u, {0, 0, 0}, (uintptr_t)fw_pkt, (uint32_t)sizeof(fw_pkt) };
    S5PtpMsg mb = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx_bad, 4u };
    s5_devlink_handle_msg(&mb);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_INVALID_PARAM);
    dl_complete_resp();

    memset(fw_pkt + 12, 0, 64u);
    memcpy(fw_pkt + 12, "A:\\HELLO.TXT", 12u);
    memcpy(fw_pkt + 12 + 64, "WORLD", 5u);
    v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_FILE_WRITE, 6u, 69u, 0u, 0u);
    S5PtpRxInfo rx_ok = { 1u, {0, 0, 0}, (uintptr_t)fw_pkt, (uint32_t)sizeof(fw_pkt) };
    S5PtpMsg mok = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx_ok, 4u };
    s5_devlink_handle_msg(&mok);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK);
    dl_complete_resp();

    /* SET_PATH + FILE_READ roundtrip */
    uint8_t sp_pkt[12 + 64];
    memset(sp_pkt, 0, sizeof(sp_pkt));
    clen = sizeof(sp_pkt); cop = S5_PTP_OP_SET_PATH; ctid = 7u;
    memcpy(sp_pkt + 0, &clen, 4u); memcpy(sp_pkt + 4, &ctype, 2u);
    memcpy(sp_pkt + 6, &cop, 2u);  memcpy(sp_pkt + 8, &ctid, 4u);
    memcpy(sp_pkt + 12, "A:\\HELLO.TXT", 12u);
    v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_SET_PATH, 7u, 0u, 0u, 0u);
    S5PtpRxInfo rx_sp = { 1u, {0, 0, 0}, (uintptr_t)sp_pkt, (uint32_t)sizeof(sp_pkt) };
    S5PtpMsg msp = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx_sp, 4u };
    s5_devlink_handle_msg(&msp);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK);
    dl_complete_resp();

    v_ptp_tx_len = 0u; v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_FILE_READ, 8u, 0u, 64u, 0u);
    assert(v_ptp_tx_len == 12u + 5u && memcmp(v_ptp_tx_buf + 12u, "WORLD", 5u) == 0);
    dl_complete_data_in();
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK &&
           v_ptp_resp.param[0] == 5u && v_ptp_resp.param[1] == 1u);
    dl_complete_resp();

    /* Multi-chunk streaming FILE_WRITE (> 4 KiB stage cap!) + auto-mkdir + chunked FILE_READ */
    assert(S5_OSD_FB_STRIDE == 1024u && S5_OSD_FB_BYTES == 1024u * 640u * 4u);
    static uint8_t big_src[6000];
    static uint8_t big_dst[6000];
    for (uint32_t i = 0u; i < sizeof(big_src); ++i) big_src[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);

    static uint8_t sw_pkt[12 + 64 + 3000];
    /* Chunk 1: OPEN | MKDIR, path + first 2500 B */
    memset(sw_pkt, 0, sizeof(sw_pkt));
    clen = 12u + 64u + 2500u; cop = S5_PTP_OP_FILE_WRITE; ctid = 9u;
    memcpy(sw_pkt + 0, &clen, 4u); memcpy(sw_pkt + 4, &ctype, 2u);
    memcpy(sw_pkt + 6, &cop, 2u);  memcpy(sw_pkt + 8, &ctid, 4u);
    memcpy(sw_pkt + 12, "A:\\SUB\\BIG.BIN", 14u);
    memcpy(sw_pkt + 12 + 64, big_src, 2500u);
    v_mkdir_calls = 0u; v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_FILE_WRITE, 9u, 64u + 2500u, S5_DEVLINK_FWR_OPEN | S5_DEVLINK_FWR_MKDIR, 0u);
    S5PtpRxInfo rx_s1 = { 1u, {0, 0, 0}, (uintptr_t)sw_pkt, clen };
    S5PtpMsg ms1 = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx_s1, 4u };
    s5_devlink_handle_msg(&ms1);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK && v_ptp_resp.param[1] == 2500u);
    assert(v_mkdir_calls == 1u && strcmp(v_last_mkdir, "A:\\SUB") == 0);
    dl_complete_resp();

    /* Chunk 2: CONT, next 2000 B */
    clen = 12u + 2000u; ctid = 10u;
    memcpy(sw_pkt + 0, &clen, 4u); memcpy(sw_pkt + 8, &ctid, 4u);
    memcpy(sw_pkt + 12, big_src + 2500u, 2000u);
    v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_FILE_WRITE, 10u, 2000u, S5_DEVLINK_FWR_CONT, 0u);
    S5PtpRxInfo rx_s2 = { 1u, {0, 0, 0}, (uintptr_t)sw_pkt, clen };
    S5PtpMsg ms2 = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx_s2, 4u };
    s5_devlink_handle_msg(&ms2);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK && v_ptp_resp.param[1] == 2000u);
    dl_complete_resp();

    /* Chunk 3: CONT | CLOSE, final 1500 B */
    clen = 12u + 1500u; ctid = 11u;
    memcpy(sw_pkt + 0, &clen, 4u); memcpy(sw_pkt + 8, &ctid, 4u);
    memcpy(sw_pkt + 12, big_src + 4500u, 1500u);
    v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_FILE_WRITE, 11u, 1500u, S5_DEVLINK_FWR_CONT | S5_DEVLINK_FWR_CLOSE, 0u);
    S5PtpRxInfo rx_s3 = { 1u, {0, 0, 0}, (uintptr_t)sw_pkt, clen };
    S5PtpMsg ms3 = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx_s3, 4u };
    s5_devlink_handle_msg(&ms3);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK && v_ptp_resp.param[1] == 1500u);
    dl_complete_resp();

    /* Read back 6,000 B across 2 chunks (3000 + 3000) via SET_PATH + FILE_READ */
    memset(sp_pkt + 12, 0, 64u);
    clen = sizeof(sp_pkt); cop = S5_PTP_OP_SET_PATH; ctid = 12u;
    memcpy(sp_pkt + 0, &clen, 4u); memcpy(sp_pkt + 6, &cop, 2u); memcpy(sp_pkt + 8, &ctid, 4u);
    memcpy(sp_pkt + 12, "A:\\SUB\\BIG.BIN", 14u);
    v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_SET_PATH, 12u, 0u, 0u, 0u);
    S5PtpRxInfo rx_sp2 = { 1u, {0, 0, 0}, (uintptr_t)sp_pkt, (uint32_t)sizeof(sp_pkt) };
    S5PtpMsg msp2 = { 0u, 0u, S5_PTP_MSG_DATA_RX_A, &rx_sp2, 4u };
    s5_devlink_handle_msg(&msp2);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK);
    dl_complete_resp();

    uint32_t got_tot = 0u;
    for (uint32_t step = 0u; step < 3u; ++step) {
        v_ptp_tx_len = 0u; v_ptp_resp_cnt = 0u;
        dl_send_cmd(S5_PTP_OP_FILE_READ, 13u + step, got_tot, 2500u, 0u);
        uint32_t chunk_n = (v_ptp_tx_len >= 12u) ? (v_ptp_tx_len - 12u) : 0u;
        assert(got_tot + chunk_n <= sizeof(big_dst));
        if (chunk_n > 0u) memcpy(big_dst + got_tot, v_ptp_tx_buf + 12u, chunk_n);
        got_tot += chunk_n;
        dl_complete_data_in();
        assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK && v_ptp_resp.param[0] == chunk_n);
        dl_complete_resp();
        if (v_ptp_resp.param[1] == 1u) break;
    }
    assert(got_tot == sizeof(big_src) && memcmp(big_src, big_dst, sizeof(big_src)) == 0);

    s5_devlink_set_transport(0);
}

static void test_heap_service(void) {
    s5_heap_init();
    S5HeapStats st;
    s5_heap_get_stats(&st);
    /* Lazy init: 0 bytes consumed until first allocation */
    assert(st.backend == S5_HEAP_BACKEND_NONE && st.pool_size == 0u && st.alloc_count == 0u);

    /* Allocate 3 blocks across 2 owners with varied alignments (default 64B, 256B, 4096B) */
    void *a = s5_heap_alloc_for_owner(1000u, 0u, 1);
    void *b = s5_heap_alloc_for_owner(8192u, 256u, 2);
    void *c = s5_heap_alloc_for_owner(4000u, 4096u, 1);
    assert(a != 0 && b != 0 && c != 0);
    assert((((uintptr_t)a) & 63u) == 0u);
    assert((((uintptr_t)b) & 255u) == 0u);
    assert((((uintptr_t)c) & 4095u) == 0u);

    memset(a, 0xAA, 1000u);
    memset(b, 0xBB, 8192u);
    memset(c, 0xCC, 4000u);

    s5_heap_get_stats(&st);
    assert(st.backend == S5_HEAP_BACKEND_HOST_MOCK);
    assert(st.alloc_count == 3u && st.used_bytes > 0u);
    uint32_t total = st.pool_size;

    /* Free middle block B and verify immediate coalescing / reuse */
    s5_heap_free(b);
    s5_heap_get_stats(&st);
    assert(st.alloc_count == 2u);

    /* Owner 1 auto-reclaim MUST free both A and C cleanly & coalesce 100% back to full pool */
    uint32_t freed_o1 = s5_heap_free_owner(1);
    assert(freed_o1 == 2u);
    s5_heap_get_stats(&st);
    assert(st.alloc_count == 0u && st.used_bytes == 0u &&
           st.free_bytes == total && st.largest_free == total);

    /* Oversized allocation must cleanly return NULL without corrupting pool */
    assert(s5_heap_alloc_for_owner(total + 4096u, 64u, 0) == 0);
    s5_heap_get_stats(&st);
    assert(st.alloc_count == 0u && st.free_bytes == total);

    s5_heap_shutdown();
    s5_heap_get_stats(&st);
    assert(st.backend == S5_HEAP_BACKEND_NONE && st.pool_size == 0u);
}

static uint32_t mock_cdu_fp_cb(void *ctx, int do_inv) {
    (void)do_inv;
    return *(const uint32_t *)ctx;
}

static void build_mock_cdu_param(uint8_t buf[0x80], uint32_t ch, uint32_t y_addr, uint32_t c_addr,
                                 uint32_t w, uint32_t h, uint32_t ys, uint32_t cs,
                                 uint32_t fmt_48, uint32_t size_limit, uint32_t max_bytes) {
    memset(buf, 0, 0x80u);
    s5_wr_u32le(buf + 0x00u, ch);
    s5_wr_u32le(buf + 0x04u, y_addr);
    s5_wr_u32le(buf + 0x08u, c_addr);
    s5_wr_u32le(buf + 0x20u, w);
    s5_wr_u32le(buf + 0x24u, h);
    s5_wr_u32le(buf + 0x28u, ys);
    s5_wr_u32le(buf + 0x2Cu, cs);
    s5_wr_u32le(buf + 0x48u, fmt_48);
    s5_wr_u32le(buf + 0x58u, size_limit);
    s5_wr_u32le(buf + 0x74u, max_bytes);
}

static uint32_t g_mock_lv_calls = 0u;
static uint32_t g_mock_lv_last_slot = 99u;
static uint32_t g_mock_lv_last_lcd = 99u;
static uint32_t g_mock_lv_last_hdmi = 99u;

static void mock_lv_apply_fn(uint32_t slot, uint32_t lcd_en, uint32_t hdmi_en) {
    g_mock_lv_calls++;
    g_mock_lv_last_slot = slot;
    g_mock_lv_last_lcd  = lcd_en;
    g_mock_lv_last_hdmi = hdmi_en;
}

static int mock_lv_hlg_fn(uint32_t style)   { return style == 0x0Cu ? 1 : 0; }
static int mock_lv_style_fn(uint32_t style) { return style == 0x0Au ? 1 : 0; }

typedef struct {
    uint8_t hit[64];
    uint32_t calls;
} MockSmpCtx;

static void mock_smp_cb(void *ctx, uint32_t u0, uint32_t u1, uint32_t worker_idx) {
    MockSmpCtx *mc = (MockSmpCtx *)ctx;
    assert(worker_idx == 0u);
    mc->calls++;
    for (uint32_t u = u0; u < u1; ++u)
        mc->hit[u]++;
}

static uint32_t sim_fw_dag_063fd3b8(const uint32_t *deps, uint32_t count,
                                     uint32_t *out_finish_order) {
    uint8_t state[32];
    for (uint32_t i = 0u; i < count; ++i) {
        state[i] = 1u; /* pending */
        if (out_finish_order) out_finish_order[i] = 0xFFFFFFFFu;
    }
    uint32_t step = 0u;
    for (uint32_t round = 0u; round <= count; ++round) {
        uint32_t done_mask = 0u; /* 0x063FD3C2: cleared at top of EVERY single-pass scan! */
        int launched = 0;
        for (uint32_t i = 0u; i < count; ++i) {
            if (state[i] == 1u && (deps[i] & ~done_mask) == 0u) {
                state[i] = 2u; /* dispatched */
                launched = 1;
            }
            if (state[i] == 4u)
                done_mask |= (1u << i); /* 0x063FD484: added AFTER checking stage[i]! */
        }
        if (!launched)
            break;
        for (uint32_t i = 0u; i < count; ++i) {
            if (state[i] == 2u) {
                state[i] = 4u;
                if (out_finish_order) out_finish_order[i] = step;
            }
        }
        step++;
    }
    uint32_t done_cnt = 0u;
    for (uint32_t i = 0u; i < count; ++i)
        if (state[i] == 4u) done_cnt++;
    return done_cnt;
}

typedef struct {
    uint32_t    calls_a;
    uint32_t    calls_b;
    uint8_t     last_dec_a;
    uint8_t     last_dec_b;
    uint8_t     last_step_a;
    uint8_t     last_action_a;
    uint32_t    last_slices_a;
    const char *exif_a;
    const char *exif_b;
} MockPhotoEffectCtx;

static void mock_photo_effect_a(void *ctx, S5PhotoPass *pass) {
    MockPhotoEffectCtx *mc = (MockPhotoEffectCtx *)ctx;
    mc->calls_a++;
    mc->last_dec_a    = pass->decimated;
    mc->last_step_a   = pass->skip_step;
    mc->last_action_a = pass->action;
    mc->last_slices_a = pass->slice_count;
    if (mc->exif_a && pass->set_exif)
        pass->set_exif(pass, mc->exif_a);
    pass->modified    = 1u;
}

static void mock_photo_effect_b(void *ctx, S5PhotoPass *pass) {
    MockPhotoEffectCtx *mc = (MockPhotoEffectCtx *)ctx;
    mc->calls_b++;
    mc->last_dec_b = pass->decimated;
    if (mc->exif_b && pass->set_exif)
        pass->set_exif(pass, mc->exif_b);
    pass->modified = 1u;
    pass->touched_partial = 1u;
}

typedef struct {
    uint32_t    calls;
    const char *text;
    int         omit;
} MockDynExifCtx;

static void mock_photo_exif_dyn_cb(void *ctx, char *out_note, uint32_t cap) {
    MockDynExifCtx *dc = (MockDynExifCtx *)ctx;
    dc->calls++;
    assert(cap == S5_PHOTO_EXIF_NOTE_MAX);
    assert(out_note[0] == '\0');
    if (dc->omit || !dc->text)
        return;
    snprintf(out_note, cap, "%s", dc->text);
}

static void test_photo_pipeline_sdk(void) {
    /* 1. MC801 MMU Bank-0/Bank-1 address translation & safety bounds */
    int cached = -1;
    assert(s5_cdu_addr_to_cpu_va(0x0E100000u, 4096u, &cached) == 0x0E100000u && cached == 1);
    assert(s5_cdu_addr_to_cpu_va(0x42000000u, 4096u, &cached) == 0xC2000000u && cached == 0);
    assert(s5_cdu_addr_to_cpu_va(0x8E100000u, 4096u, &cached) == 0x0E100000u && cached == 1);
    assert(s5_cdu_addr_to_cpu_va(0xC2000000u, 4096u, &cached) == 0xC2000000u && cached == 0);
    assert(s5_cdu_addr_to_cpu_va(0x05000000u, 4096u, &cached) == 0u);
    assert(s5_cdu_addr_to_cpu_va(0x0E100010u, 4096u, &cached) == 0u);
    assert(s5_cdu_addr_to_cpu_va(0x3FFFFF00u, 4096u, &cached) == 0u);

    /* 2. hw_is_est MUST check ONLY param+0x74 == 0xFFFFFFFF (param+0x58==1 also occurs on final!) */
    uint8_t pbuf[0x80];
    S5CduRawInfo raw;
    build_mock_cdu_param(pbuf, 0u, 0x10000000u, 0x12000000u, 6000u, 4000u, 6016u, 6016u, 1u, 1u, 0x100000u);
    s5_cdu_decode_raw(pbuf, &raw);
    assert(raw.size_limit == 1u && raw.hw_is_est == 0u && raw.is_est == 0u);

    build_mock_cdu_param(pbuf, 0u, 0x10000000u, 0x12000000u, 6000u, 4000u, 6016u, 6016u, 1u, 1u, 0xFFFFFFFFu);
    s5_cdu_decode_raw(pbuf, &raw);
    assert(raw.hw_is_est == 1u && raw.is_est == 1u);

    /* 3. DC-S5 V2.9 MCU-8 up (0x0654B760) & down (0x06541D46) decimation matcher */
    assert(s5_cdu_decimation_step(18048u, 18048u, 1336u, 6016u, 6016u, 4000u) == 3u);
    assert(s5_cdu_decimation_step(18048u, 18048u, 1328u, 6016u, 6016u, 4000u) == 3u);
    assert(s5_cdu_decimation_step(2048u,  2048u,  768u,  1024u, 1024u, 1536u) == 2u);
    assert(s5_cdu_decimation_step(18048u, 18048u, 800u,  6016u, 6016u, 4000u) == 0u);
    assert(s5_cdu_decimation_step(12032u, 6016u,  2000u, 6016u, 6016u, 4000u) == 0u);

    /* 4. Tight-pack 6000x1540 k=3 MCU-8 up clamp (bake_h == 514) + exact-once + Bayer parity */
    S5CduFrame fr;
    const uint32_t w6 = 6000u, s6 = 6016u, fh6 = 1540u, est_h6 = 520u;
    const uint32_t y6 = 0x10000000u, c6 = y6 + fh6 * s6;
    build_mock_cdu_param(pbuf, 0u, y6, c6, w6, est_h6, s6 * 3u, s6 * 3u, 1u, 1u, 0xFFFFFFFFu);
    s5_cdu_decode_raw(pbuf, &raw);
    assert(raw.decimated == 1u && raw.est_k == 3u);
    assert(s5_cdu_validate_and_map(&raw, 1024u, 512u, &fr) == S5_CDU_MAP_OK);
    assert(fr.bake_h == 514u);
    assert(fr.y_va + fr.y_bytes <= fr.c_va);

    S5CduTracker tr;
    s5_cdu_tracker_reset(&tr);
    S5CduPlan plan1, plan2, plan_dup;
    uint32_t fp = 0xCAFEBABEu;
    s5_cdu_plan_pass(&tr, &fr, 1u, 1, mock_cdu_fp_cb, &fp, &plan1);
    assert(plan1.action == S5_CDU_ACT_BAKE_EST && plan1.slice_count == 1u);
    assert(plan1.slices[0].h == 514u && plan1.slices[0].dith_mul == 1u && plan1.slices[0].dith_add == 0u);
    s5_cdu_commit_pass(&tr, &fr, &plan1, 1u, fp);

    /* Interleave 160x120 EXIF thumbnail (ERR_GEOM) + 6 unrelated burst frames + multi-step k=2 collision */
    uint8_t th_buf[0x80];
    S5CduRawInfo th_raw;
    S5CduFrame th_fr;
    build_mock_cdu_param(th_buf, 0u, 0x15000000u, 0x15100000u, 160u, 120u, 256u, 256u, 1u, 0u, 0u);
    s5_cdu_decode_raw(th_buf, &th_raw);
    assert(s5_cdu_validate_and_map(&th_raw, 1024u, 512u, &th_fr) == S5_CDU_MAP_ERR_GEOM);

    for (uint32_t bi = 0u; bi < 6u; ++bi) {
        uint8_t bbuf[0x80];
        S5CduRawInfo braw;
        S5CduFrame bfr;
        S5CduPlan bplan;
        build_mock_cdu_param(bbuf, bi & 1u, 0x16000000u + bi * 0x800000u, 0x16300000u + bi * 0x800000u,
                             1920u, 1280u, 1920u, 1920u, 1u, 0u, 0u);
        s5_cdu_decode_raw(bbuf, &braw);
        assert(s5_cdu_validate_and_map(&braw, 1024u, 512u, &bfr) == S5_CDU_MAP_OK);
        s5_cdu_plan_pass(&tr, &bfr, 1u, 1, mock_cdu_fp_cb, &fp, &bplan);
        assert(bplan.action == S5_CDU_ACT_BAKE_FULL);
        s5_cdu_commit_pass(&tr, &bfr, &bplan, 1u, fp);
    }

    /* Multi-step decimated collision (k=2 over same y6,c6 while k=3 is pending) must SKIP_EST & keep k=3 */
    uint8_t k2_buf[0x80];
    S5CduRawInfo k2_raw;
    S5CduFrame k2_fr;
    S5CduPlan k2_plan;
    build_mock_cdu_param(k2_buf, 0u, y6, c6, w6, 770u, s6 * 2u, s6 * 2u, 1u, 1u, 0xFFFFFFFFu);
    s5_cdu_decode_raw(k2_buf, &k2_raw);
    assert(s5_cdu_validate_and_map(&k2_raw, 1024u, 512u, &k2_fr) == S5_CDU_MAP_OK);
    s5_cdu_plan_pass(&tr, &k2_fr, 1u, 1, mock_cdu_fp_cb, &fp, &k2_plan);
    assert(k2_plan.action == S5_CDU_ACT_SKIP_EST);

    static uint8_t hit[4096];
    memset(hit, 0, sizeof(hit));
    for (uint32_t r = 0u; r < plan1.slices[0].h; ++r) {
        uint32_t rp = plan1.slices[0].phys_row0 + r * plan1.slices[0].phys_step;
        assert(rp < fh6);
        assert(((r * plan1.slices[0].dith_mul + plan1.slices[0].dith_add) & 1u) == (rp & 1u));
        hit[rp]++;
    }

    build_mock_cdu_param(pbuf, 0u, y6, c6, w6, fh6, s6, s6, 1u, 1u, 0x100000u);
    s5_cdu_decode_raw(pbuf, &raw);
    assert(s5_cdu_validate_and_map(&raw, 1024u, 512u, &fr) == S5_CDU_MAP_OK);
    s5_cdu_plan_pass(&tr, &fr, 1u, 1, mock_cdu_fp_cb, &fp, &plan2);
    assert(plan2.action == S5_CDU_ACT_BAKE_REMAINDER && plan2.skip_step == 3u && plan2.slice_count == 2u);
    for (uint32_t si = 0u; si < plan2.slice_count; ++si) {
        const S5CduSlice *sl = &plan2.slices[si];
        for (uint32_t r = 0u; r < sl->h; ++r) {
            uint32_t rp = sl->phys_row0 + r * sl->phys_step;
            assert(rp < fh6);
            assert(((r * sl->dith_mul + sl->dith_add) & 1u) == (rp & 1u));
            hit[rp]++;
        }
    }
    for (uint32_t rp = 0u; rp < fh6; ++rp)
        assert(hit[rp] == 1u);
    s5_cdu_commit_pass(&tr, &fr, &plan2, 1u, fp);

    /* Exact retry skipped; DRAM pool reuse via hw_is_est==1 triggers k=2 MCU-8 down tail + even Bayer */
    s5_cdu_plan_pass(&tr, &fr, 1u, 1, mock_cdu_fp_cb, &fp, &plan_dup);
    assert(plan_dup.action == S5_CDU_ACT_SKIP_DUP);

    const uint32_t w2 = 1024u, fh2 = 1536u, est_h2_dn = 760u;
    build_mock_cdu_param(pbuf, 0u, y6, c6, w2, est_h2_dn, w2 * 2u, w2 * 2u, 1u, 1u, 0xFFFFFFFFu);
    s5_cdu_decode_raw(pbuf, &raw);
    assert(s5_cdu_validate_and_map(&raw, 1024u, 512u, &fr) == S5_CDU_MAP_OK);
    s5_cdu_plan_pass(&tr, &fr, 1u, 1, mock_cdu_fp_cb, &fp, &plan1);
    assert(plan1.action == S5_CDU_ACT_BAKE_EST && plan1.slices[0].dith_mul == 0u && plan1.slices[0].dith_add == 0u);
    s5_cdu_commit_pass(&tr, &fr, &plan1, 1u, fp);

    memset(hit, 0, sizeof(hit));
    for (uint32_t r = 0u; r < plan1.slices[0].h; ++r) {
        uint32_t rp = plan1.slices[0].phys_row0 + r * plan1.slices[0].phys_step;
        assert(((r * plan1.slices[0].dith_mul + plan1.slices[0].dith_add) & 1u) == (rp & 1u));
        hit[rp]++;
    }
    build_mock_cdu_param(pbuf, 0u, y6, c6, w2, fh2, w2, w2, 1u, 0u, 0u);
    s5_cdu_decode_raw(pbuf, &raw);
    assert(s5_cdu_validate_and_map(&raw, 1024u, 512u, &fr) == S5_CDU_MAP_OK);
    s5_cdu_plan_pass(&tr, &fr, 1u, 1, mock_cdu_fp_cb, &fp, &plan2);
    assert(plan2.action == S5_CDU_ACT_BAKE_REMAINDER && plan2.slice_count == 2u);
    for (uint32_t si = 0u; si < plan2.slice_count; ++si) {
        const S5CduSlice *sl = &plan2.slices[si];
        for (uint32_t r = 0u; r < sl->h; ++r) {
            uint32_t rp = sl->phys_row0 + r * sl->phys_step;
            assert(((r * sl->dith_mul + sl->dith_add) & 1u) == (rp & 1u));
            hit[rp]++;
        }
    }
    for (uint32_t rp = 0u; rp < fh2; ++rp)
        assert(hit[rp] == 1u);

    /* NV12 decimated view left untouched (SKIP_EST) */
    build_mock_cdu_param(pbuf, 1u, 0x1A000000u, 0x1B000000u, 1024u, 256u, 2048u, 2048u, 0u, 1u, 0xFFFFFFFFu);
    s5_cdu_decode_raw(pbuf, &raw);
    assert(s5_cdu_validate_and_map(&raw, 1024u, 256u, &fr) == S5_CDU_MAP_OK);
    s5_cdu_plan_pass(&tr, &fr, 1u, 1, mock_cdu_fp_cb, &fp, &plan1);
    assert(plan1.action == S5_CDU_ACT_SKIP_EST);

    /* 5. Still DAG Serialization: add Resizer->CDU edge on shared y_pa, preserve cycle-freedom */
    uint32_t deps[5]  = { 0u, 0x01u, 0x01u, 0x08u, 0u };
    uint8_t  kinds[5] = { 0u, 1u,    4u,    1u,    5u };
    uint32_t ys[5]    = { 0u, 0x20000000u, 0x20000000u, 0x21000000u, 0x20000000u };
    /* Add cycle guard case: stage 1 transitively depends on stage 2 via stage 3 -> cannot add 2<-1 */
    deps[3] = 0x04u;
    deps[1] = 0x08u; /* 1 depends on 3 depends on 2 */
    uint32_t added = s5_still_dag_add_edges(deps, kinds, ys, 5u);
    assert(added == 1u);          /* only stage 4 gets edge 4<-1; stage 2 skips 2<-1 to avoid cycle */
    assert((deps[2] & (1u << 1)) == 0u);
    assert((deps[4] & (1u << 1)) != 0u);
    assert((deps[2] & (1u << 3)) == 0u); /* different y_pa untouched */

    /* 5B. Real DC-S5 DAG A (0x0653F322) + 0x063FD3B8 single-pass forward-scan hang regression test!
     * Stage 4 (CDU Est) initially sits BEFORE stages 5 & 6 (MPF/Postview Resizers). Adding 4<-5,6
     * without topological reordering DEADLOCKS 0x063FD3B8 (<8 finish); s5_still_dag_topo_order()
     * moves stages 5 & 6 before 4 and remaps dep_mask so all bits satisfy b < i and 8/8 finish! */
    uint32_t d8_deps[8]  = { 0u, 0u, 0u, 0x03u, (1u << 3), (1u << 3), (1u << 5), (1u << 4) | (1u << 6) };
    uint8_t  d8_kinds[8] = { 0x0Bu, 0x0Cu, 0x0Eu, 1u, 4u, 1u, 1u, 5u };
    uint32_t d8_ys[8]    = { 0u, 0u, 0u, 0u, 0x20000000u, 0x20000000u, 0x20000000u, 0x20000000u };
    uint32_t d8_fin[8];
    uint32_t d8_added = s5_still_dag_add_edges(d8_deps, d8_kinds, d8_ys, 8u);
    assert(d8_added == 3u); /* 4<-5, 4<-6, 7<-5 */
    assert(sim_fw_dag_063fd3b8(d8_deps, 8u, d8_fin) < 8u); /* Unreordered forward-bit MUST deadlock! */

    uint8_t new_to_old[S5_DAG_MAX_STAGES], old_to_new[S5_DAG_MAX_STAGES];
    assert(s5_still_dag_topo_order(d8_deps, 8u, new_to_old, old_to_new) == 1);
    assert(old_to_new[0] == 0u && old_to_new[1] == 1u && old_to_new[2] == 2u && old_to_new[3] == 3u);
    assert(old_to_new[5] < old_to_new[4] && old_to_new[6] < old_to_new[4] && old_to_new[4] < old_to_new[7]);
    for (uint32_t i = 0u; i < 8u; ++i) {
        uint32_t allowed = (i == 0u) ? 0u : ((1u << i) - 1u);
        assert((d8_deps[i] & ~allowed) == 0u);
    }
    assert(sim_fw_dag_063fd3b8(d8_deps, 8u, d8_fin) == 8u);
    assert(d8_fin[old_to_new[5]] < d8_fin[old_to_new[4]]);
    assert(d8_fin[old_to_new[6]] < d8_fin[old_to_new[4]]);
    assert(d8_fin[old_to_new[4]] < d8_fin[old_to_new[7]]);

    /* 5C. Core Photo Pipeline Service (s5_photo.c): refcount, decimated filtering, owner cleanup */
    s5_hook_init();
    s5_photo_init();
    uint32_t core_fp = 0x11223344u;
    s5_photo_test_set_fp_cb(mock_cdu_fp_cb, &core_fp);

    MockPhotoEffectCtx pctx;
    memset(&pctx, 0, sizeof(pctx));
    const S5PhotoEffectSpec spec_a = {
        .plugin_fourcc = 0x4C555431u,
        .flags         = S5_PHOTO_FLAG_DECIMATED_NV16 | S5_PHOTO_FLAG_NV12,
        .min_w         = 1024u,
        .min_h         = 512u,
        .ctx           = &pctx,
        .process       = mock_photo_effect_a,
    };
    const S5PhotoEffectSpec spec_b = {
        .plugin_fourcc = 0x53544D50u,
        .flags         = S5_PHOTO_FLAG_NV12, /* full-frame only (not decimated) */
        .min_w         = 1024u,
        .min_h         = 512u,
        .ctx           = &pctx,
        .process       = mock_photo_effect_b,
    };

    s5_photo_set_loading_owner(0);
    S5PhotoHandle ha = s5_photo_register(&spec_a);
    s5_photo_set_loading_owner(1);
    S5PhotoHandle hb = s5_photo_register(&spec_b);
    s5_photo_set_loading_owner(-1);
    assert(ha >= 0 && hb >= 0 && ha != hb);

    uint32_t dag_ref = 99u;
    (void)s5_photo_get_dag_stats(&dag_ref);
    assert(dag_ref == 2u);

    /* Pass 1: decimated NV16 -> only Effect A runs; Pass 2: full NV16 -> both run; Pass 3 retry -> 0 run */
    uint8_t ph_buf[0x80];
    build_mock_cdu_param(ph_buf, 0u, 0x18000000u, 0x19000000u, 6000u, 520u, 6016u * 3u, 6016u * 3u, 1u, 1u, 0xFFFFFFFFu);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(pctx.calls_a == 1u && pctx.calls_b == 0u && pctx.last_dec_a == 1u);

    build_mock_cdu_param(ph_buf, 0u, 0x18000000u, 0x19000000u, 6000u, 1540u, 6016u, 6016u, 1u, 1u, 0x100000u);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(pctx.calls_a == 2u && pctx.calls_b == 1u);
    assert(pctx.last_action_a == S5_PHOTO_ACT_BAKE_REMAINDER && pctx.last_step_a == 3u && pctx.last_slices_a == 2u);
    assert(pctx.last_dec_b == 0u);

    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(pctx.calls_a == 2u && pctx.calls_b == 1u); /* Exact retry skipped! */

    /* Active refcount -> 0 triggers 0-overhead bypass */
    assert(s5_photo_set_active(ha, 0) == 0);
    (void)s5_photo_get_dag_stats(&dag_ref);
    assert(dag_ref == 1u);
    assert(s5_photo_set_active(hb, 0) == 0);
    (void)s5_photo_get_dag_stats(&dag_ref);
    assert(dag_ref == 0u);

    build_mock_cdu_param(ph_buf, 0u, 0x18800000u, 0x19800000u, 1920u, 1280u, 1920u, 1920u, 1u, 0u, 0u);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(pctx.calls_a == 2u && pctx.calls_b == 1u);

    /* Re-activate both, then release owner 0 -> drops Effect A, preserves Effect B */
    assert(s5_photo_set_active(ha, 1) == 0 && s5_photo_set_active(hb, 1) == 0);
    s5_photo_release_owner(0);
    (void)s5_photo_get_dag_stats(&dag_ref);
    assert(dag_ref == 1u);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(pctx.calls_a == 2u && pctx.calls_b == 2u);

    /* 6. EXIF Software (0x0131) callback annotation, sanitization, multi-plugin join & lifecycle cleanup */
    uint32_t exif_len = 0u;
    assert(s5_photo_test_get_exif_sw(&exif_len) == 0 && exif_len == 0u); /* No note -> stock fallback */
    assert(s5_photo_set_active(hb, 1) == 0);
    pctx.exif_b = "LUT: Kodak 2383";
    build_mock_cdu_param(ph_buf, 0u, 0x1A000000u, 0x1A800000u, 1920u, 1280u, 1920u, 1920u, 1u, 0u, 0u);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    const char *sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && strcmp(sw, "Ver.#.# | LUT: Kodak 2383") == 0 && exif_len == 26u);

    /* Control-char / non-ASCII sanitization + slot-order join (hc reused freed slot 0 ahead of hb slot 1) + length cap */
    S5PhotoHandle hc = s5_photo_register(&spec_a);
    assert(hc >= 0 && hc != hb);
    assert(s5_photo_set_exif(hc, " \x01" "FilmGrain\x7F\n  ") == 0);
    sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && strcmp(sw, "Ver.#.# | FilmGrain / LUT: Kodak 2383") == 0 && exif_len == 38u);

    /* Overlong multi-plugin note cleanly truncates at <= S5_PHOTO_EXIF_SW_MAX - 1 chars + NUL */
    assert(s5_photo_set_exif(hc, "VeryLongPluginEffectAnnotationNameForCapTest") == 0);
    sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && exif_len == S5_PHOTO_EXIF_SW_MAX && strlen(sw) == S5_PHOTO_EXIF_SW_MAX - 1u);

    /* Deactivating or unregistering drops only that slot's EXIF note and restores stock when empty */
    assert(s5_photo_set_active(hc, 0) == 0);
    sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && strcmp(sw, "Ver.#.# | LUT: Kodak 2383") == 0);
    assert(s5_photo_unregister(hb) == 0);
    assert(s5_photo_test_get_exif_sw(&exif_len) == 0 && exif_len == 0u);

    s5_photo_shutdown();
    s5_hook_remove_all();

    /* 7. EXIF-only zero-CDU/DAG bypass modes (process == NULL & live on_exif callback) */
    s5_photo_init();
    assert(s5_hook_active_count() == 0u);

    /* 7A. Static/event-driven EXIF-only plugin (process = NULL, on_exif = NULL) */
    const S5PhotoEffectSpec spec_exif_static = {
        .plugin_fourcc = 0x4C454E53u, /* LENS */
        .flags         = 0u,
        .ctx           = 0,
        .process       = 0,
        .on_exif       = 0,
    };
    s5_photo_set_loading_owner(3);
    S5PhotoHandle he = s5_photo_register(&spec_exif_static);
    s5_photo_set_loading_owner(-1);
    assert(he >= 0);
    assert(s5_hook_active_count() == 0u); /* No CDU or Still-DAG hooks installed! */
    (void)s5_photo_get_dag_stats(&dag_ref);
    assert(dag_ref == 0u);
    s5_photo_test_cdu_dispatch('B', ph_buf); /* Zero-overhead CDU bypass */
    assert(s5_photo_set_exif(he, "Lens 50mm f/1.8") == 0);
    sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && strcmp(sw, "Ver.#.# | Lens 50mm f/1.8") == 0);
    assert(s5_photo_set_active(he, 0) == 0);
    assert(s5_photo_test_get_exif_sw(&exif_len) == 0 && exif_len == 0u);
    assert(s5_photo_unregister(he) == 0);

    /* 7B. Dynamic per-shot EXIF-only plugin (process = NULL, on_exif = cb) */
    MockDynExifCtx dctx;
    memset(&dctx, 0, sizeof(dctx));
    const S5PhotoEffectSpec spec_exif_dyn = {
        .plugin_fourcc = 0x44594E45u, /* DYNE */
        .flags         = 0u,
        .ctx           = &dctx,
        .process       = 0,
        .on_exif       = mock_photo_exif_dyn_cb,
    };
    s5_photo_set_loading_owner(2);
    S5PhotoHandle hd = s5_photo_register(&spec_exif_dyn);
    s5_photo_set_loading_owner(-1);
    assert(hd >= 0);
    assert(s5_hook_active_count() == 0u);
    (void)s5_photo_get_dag_stats(&dag_ref);
    assert(dag_ref == 0u);

    dctx.text = "Shot #1";
    sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && strcmp(sw, "Ver.#.# | Shot #1") == 0 && dctx.calls == 1u);

    dctx.text = " \x07" "Shot #2\n";
    sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && strcmp(sw, "Ver.#.# | Shot #2") == 0 && dctx.calls == 2u);

    dctx.omit = 1;
    assert(s5_photo_test_get_exif_sw(&exif_len) == 0 && exif_len == 0u && dctx.calls == 3u);
    assert(s5_photo_unregister(hd) == 0);

    /* 7C. Mixed Pixel plugin (slot 0) + Dynamic EXIF-only plugin (slot 1) + owner unload */
    MockPhotoEffectCtx pctx2;
    memset(&pctx2, 0, sizeof(pctx2));
    pctx2.exif_a = "Cinema";
    S5PhotoEffectSpec spec_mix_px = spec_a;
    spec_mix_px.ctx = &pctx2;
    s5_photo_set_loading_owner(1);
    S5PhotoHandle hpx = s5_photo_register(&spec_mix_px);
    s5_photo_set_loading_owner(2);
    S5PhotoHandle hdy = s5_photo_register(&spec_exif_dyn);
    s5_photo_set_loading_owner(-1);
    assert(hpx == 0 && hdy == 1);

    build_mock_cdu_param(ph_buf, 0u, 0x1B000000u, 0x1B800000u, 1920u, 1280u, 1920u, 1920u, 1u, 0u, 0u);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    dctx.omit = 0;
    dctx.text = "Dyn #3";
    sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && strcmp(sw, "Ver.#.# | Cinema / Dyn #3") == 0);

    s5_photo_release_owner(2);
    sw = s5_photo_test_get_exif_sw(&exif_len);
    assert(sw != 0 && strcmp(sw, "Ver.#.# | Cinema") == 0);

    s5_photo_shutdown();
    s5_hook_remove_all();

    /* 6. Live View 9^3 LUT + Suppression + Playback AVIO suppression state machine */
    S5LvMockHw hw;
    memset(&hw, 0, sizeof(hw));
    hw.slot_ptrs[1]    = 0x06E30000u;
    hw.photo_style     = 0x01u;
    hw.direct_apply_fn = mock_lv_apply_fn;
    uint16_t beef[S5_LV_BEEF9_WORDS];
    memset(beef, 0, sizeof(beef));
    beef[0] = 0xBEEFu; beef[1] = 1u;
    S5LvLutState lv;
    s5_lv_lut_init(&lv, 0, beef);
    lv.beef_addr = 0x070EC480u;
    lv.mock_hw   = &hw;

    g_mock_lv_calls = 0u;
    assert(s5_lv_lut_on_hlg_gate(&lv, 0x0Cu, 1, mock_lv_hlg_fn) == 0);
    assert(s5_lv_lut_on_style_gate(&lv, 0x01u, 1, mock_lv_style_fn) == 1);
    s5_lv_lut_on_apply(&lv, 0u, 0u, 0u, 1, 1, mock_lv_apply_fn);
    assert(g_mock_lv_calls == 1u && g_mock_lv_last_slot == 1u && g_mock_lv_last_lcd == 1u && g_mock_lv_last_hdmi == 1u);
    assert(hw.slot_ptrs[1] == 0x070EC480u && lv.applied == 1u && lv.boot_sync == 0u);

    /* Suppression=1 defers disable without sticking force_dirty, then clears cleanly on suppress=0 */
    hw.force_dirty[0] = 0u;
    hw.force_dirty[1] = 0u;
    hw.suppress = 1u;
    s5_lv_lut_sync(&lv, 0);
    assert(lv.pending_disable == 1u && hw.force_dirty[0] == 0u && hw.slot_ptrs[1] == 0x06E30000u);
    hw.suppress = 0u;
    assert(s5_lv_lut_on_style_gate(&lv, 0x01u, 0, mock_lv_style_fn) == 0);
    assert(lv.pending_disable == 0u && hw.force_dirty[0] == 1u);

    /* Playback mode (disp_mode=2) restores stock Slot 1 and suppresses V-Log View Assist */
    hw.disp_mode = 2u;
    s5_lv_lut_on_apply(&lv, 1u, 1u, 1u, 1, 1, mock_lv_apply_fn);
    assert(hw.slot_ptrs[1] == 0x06E30000u && g_mock_lv_last_slot == 0u &&
           g_mock_lv_last_lcd == 0u && g_mock_lv_last_hdmi == 0u);

    /* 7. SMP Pool host synchronous chunk runner */
    S5SmpPool smp;
    uint32_t dummy_stk[2][256];
    s5_smp_pool_init(&smp, dummy_stk, (uint32_t)sizeof(dummy_stk[0]), 4u);
    MockSmpCtx mc;
    memset(&mc, 0, sizeof(mc));
    S5SmpRunStats stats;
    s5_smp_pool_run(&smp, 1, 50u, 16u, 64u, mock_smp_cb, &mc, &stats);
    assert(mc.calls == 4u && stats.units_done[0] == 50u);
    for (uint32_t u = 0u; u < 50u; ++u)
        assert(mc.hit[u] == 1u);
    for (uint32_t u = 50u; u < 64u; ++u)
        assert(mc.hit[u] == 0u);

    /* 8. Core streaming File I/O + Panasonic whence (1=SET, 2=CUR, 4=END) Seek */
    vsd_reset();
    uint32_t sfd = 0u;
    const char *stream_payload = "0123456789ABCDEF";
    assert(s5_file_open("A:\\LUT\\CACHE\\STRMTEST.BIN", S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &sfd) == S5_OK && sfd != 0u);
    assert(s5_file_stream_write(sfd, stream_payload, 16u) == S5_OK);
    s5_file_stream_close(sfd);
    assert(strstr(v_last_mkdir, "CACHE") != 0);

    sfd = 0u;
    assert(s5_file_open("A:\\LUT\\CACHE\\STRMTEST.BIN", S5_FOPEN_READ, &sfd) == S5_OK && sfd != 0u);
    char sbuf[16];
    memset(sbuf, 0, sizeof(sbuf));
    assert(s5_file_stream_seek(sfd, 6, S5_SEEK_SET) == S5_OK);
    assert(s5_file_stream_read(sfd, sbuf, 4u) == 4u && memcmp(sbuf, "6789", 4u) == 0);
    assert(s5_file_stream_seek(sfd, -6, S5_SEEK_CUR) == S5_OK);
    assert(s5_file_stream_read(sfd, sbuf, 4u) == 4u && memcmp(sbuf, "4567", 4u) == 0);
    assert(s5_file_stream_seek(sfd, -4, S5_SEEK_END) == S5_OK);
    assert(s5_file_stream_read(sfd, sbuf, 4u) == 4u && memcmp(sbuf, "CDEF", 4u) == 0);
    assert(s5_file_stream_read(sfd, sbuf, 1u) == 0u); /* exact EOF */
    assert(s5_file_stream_seek(sfd, 32, S5_SEEK_SET) == S5_ERR_IO);  /* past EOF */
    assert(s5_file_stream_seek(sfd, -1, S5_SEEK_SET) == S5_ERR_INVAL);
    assert(s5_file_stream_seek(sfd, 1, S5_SEEK_END) == S5_ERR_INVAL);
    s5_file_stream_close(sfd);
}

typedef struct {
    int      stop_after;
    int      count;
    int      dir_count;
    int      saw_mods;
    int      saw_lut17;
    uint64_t lut17_size;
} HostDirTestCtx;

static int host_dir_test_cb(const S5DirEntry *e, void *ctx) {
    HostDirTestCtx *c = (HostDirTestCtx *)ctx;
    c->count++;
    if (e->attr & S5_DIR_ATTR_DIR) c->dir_count++;
    if (strcmp(e->name, "MODS") == 0 && (e->attr & S5_DIR_ATTR_DIR)) c->saw_mods = 1;
    if (strcmp(e->name, "LUT17.S5P") == 0) { c->saw_lut17 = 1; c->lut17_size = e->size; }
    assert(e->year == 2026u && e->month == 12u && e->day == 1u);
    if (c->stop_after > 0 && c->count >= c->stop_after) return 0;
    return 1;
}

static void test_dir_list(void) {
    vsd_reset();
    v_find_close_calls = 0u;
    assert(s5_file_write_all("A:\\S5_DK.BIN", "CORE", 4u) == S5_OK);
    assert(s5_file_write_all("A:\\TEST.TXT", "HELLO_WORLD", 11u) == S5_OK);
    assert(s5_file_write_all("A:\\MODS\\LIST.TXT", "lut17.s5p\n", 10u) == S5_OK);
    assert(s5_file_write_all("A:\\MODS\\LUT17.S5P", "1234567890123456", 16u) == S5_OK);
    assert(s5_file_write_all("B:\\CARD2.TXT", "B2", 2u) == S5_OK);

    /* 1. Root A:\ -> S5_DK.BIN, TEST.TXT, MODS/ */
    HostDirTestCtx c = { 0 };
    assert(s5_dir_list("A:\\", host_dir_test_cb, &c) == 3);
    assert(c.count == 3 && c.dir_count == 1 && c.saw_mods == 1);

    /* 2. Subdir A:\MODS (without and with trailing backslash) */
    memset(&c, 0, sizeof(c));
    assert(s5_dir_list("A:\\MODS", host_dir_test_cb, &c) == 2);
    assert(c.count == 2 && c.dir_count == 0 && c.saw_lut17 == 1 && c.lut17_size == 16u);
    memset(&c, 0, sizeof(c));
    assert(s5_dir_list("A:\\MODS\\", host_dir_test_cb, &c) == 2);
    assert(c.saw_lut17 == 1);

    /* 3. Early stop callback (return 0 stops after 1st entry) */
    memset(&c, 0, sizeof(c));
    c.stop_after = 1;
    assert(s5_dir_list("A:\\", host_dir_test_cb, &c) == 1);
    assert(c.count == 1);

    /* 4. Empty dir -> 0 entries (0xA508 treated as OK) */
    memset(&c, 0, sizeof(c));
    assert(s5_dir_list("A:\\EMPTY", host_dir_test_cb, &c) == 0);
    assert(c.count == 0);

    /* 5. Card B:\ isolation */
    memset(&c, 0, sizeof(c));
    assert(s5_dir_list("B:\\", host_dir_test_cb, &c) == 1);
    assert(v_find_close_calls == 6u);

    /* 6. Strict FAT32 8.3 & bounds rejection */
    assert(s5_dir_list(NULL, host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:\\", NULL, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("C:\\", host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:/MODS", host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:\\BAD.DIR", host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:\\TOOLONGDIR", host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:\\\\MODS", host_dir_test_cb, &c) == S5_ERR_INVAL);
}

typedef struct {
    uint32_t  hits;
    uint32_t  last_key_id;
    uint32_t  last_ui_key;
    uint32_t  last_ev;
    uint32_t  last_b1;
    char     *order_buf;
    uint32_t *order_len;
    char      tag;
    int       ret_code;
} HostKeyTestCtx;

static int host_key_cb(void *ctx, const S5KeyEvent *ev) {
    HostKeyTestCtx *hc = (HostKeyTestCtx *)ctx;
    hc->hits++;
    hc->last_key_id = ev->key_id;
    hc->last_ui_key = ev->ui_key;
    hc->last_ev     = ev->ev_flags;
    hc->last_b1     = ev->b1_trig;
    if (hc->tag && hc->order_buf && hc->order_len && *hc->order_len + 1u < 16u) {
        hc->order_buf[(*hc->order_len)++] = hc->tag;
        hc->order_buf[*hc->order_len]     = '\0';
    }
    return hc->ret_code;
}

static void test_key_service(void) {
    s5_key_init();

    /* 1. Hardware-verified catalog completeness & exact VAs/bitmasks */
    assert(s5_key_desc_count() == 97u);
    const S5KeyDesc *d_af = s5_key_get_desc(S5_KEY_ID_AF_MODE);
    assert(d_af && d_af->bank == S5_KEY_BANK_B0 && d_af->mask == 0x00200000u && d_af->fw_lv_va == 0x0664979Cu);
    const S5KeyDesc *d_afmf = s5_key_get_desc(S5_KEY_ID_AF_MF);
    assert(d_afmf && d_afmf->bank == S5_KEY_BANK_B0 && d_afmf->mask == 0x00020000u && d_afmf->fw_lv_va == 0x06649D1Au);
    const S5KeyDesc *d_del = s5_key_get_desc(S5_KEY_ID_DELETE);
    assert(d_del && d_del->bank == S5_KEY_BANK_B0 && d_del->mask == 0x00000080u && d_del->fw_lv_va == 0x0664999Eu);
    const S5KeyDesc *d_fn2 = s5_key_get_desc(S5_KEY_ID_FN2);
    assert(d_fn2 && d_fn2->bank == S5_KEY_BANK_B0 && d_fn2->mask == 0x00100000u && d_fn2->fw_lv_va == 0x0664977Eu);
    const S5KeyDesc *d_lfn = s5_key_get_desc(S5_KEY_ID_LENS_FN);
    assert(d_lfn && d_lfn->bank == S5_KEY_BANK_B1 && d_lfn->mask == 0x00008000u && d_lfn->fw_lv_va == 0x0664C888u);
    const S5KeyDesc *d_fdl = s5_key_get_desc(S5_KEY_ID_FRONT_DIAL_R);
    assert(d_fdl && d_fdl->bank == S5_KEY_BANK_B1 && d_fdl->mask == 0x00000002u && d_fdl->fw_lv_va == 0x0664A3E6u);
    const S5KeyDesc *d_joy = s5_key_get_desc(S5_KEY_ID_JOY_CENTER);
    assert(d_joy && d_joy->bank == S5_KEY_BANK_B2 && d_joy->mask == 0x00000010u && d_joy->fw_lv_va == 0x06647CA0u);
    assert(s5_key_get_desc(9999u) == NULL);

    /* 2. Screen classification (LIVEVIEW / MENU / PLAYBACK) */
    S5ScreenState st;
    s5_key_test_set_screen(0x1001u, 1u, 0u, 1u, 1u, 0u, 1u);
    assert(s5_key_get_screen_state(&st) == S5_KEY_SCOPE_LIVEVIEW && st.is_live_shooting == 1u);
    assert(s5_is_live_shooting_view() == 1);
    s5_key_test_set_screen(0x5020u, 1u, 1u, 0u, 0u, 1u, 1u);
    assert(s5_key_get_screen_state(&st) == S5_KEY_SCOPE_MENU && st.is_live_shooting == 0u);
    assert(s5_is_live_shooting_view() == 0);
    s5_key_test_set_screen(0x3001u, 2u, 0u, 0u, 0u, 1u, 2u);
    assert(s5_key_get_screen_state(&st) == S5_KEY_SCOPE_PLAYBACK && st.is_live_shooting == 0u);
    assert(s5_is_live_shooting_view() == 0);

    /* 3. Targeted AF_MODE hook (LIVEVIEW + PRESS only) */
    HostKeyTestCtx ctx_af = { .ret_code = S5_KEY_CONSUME };
    s5_key_set_loading_owner(3);
    S5KeyHookSpec sp_af = {
        .plugin_fourcc = 0x54535431u, .key_id = S5_KEY_ID_AF_MODE,
        .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_PRESS,
        .priority = 5, .ctx = &ctx_af, .on_key = host_key_cb,
    };
    S5KeyHandle h_af = s5_key_register(&sp_af);
    assert(h_af >= 0);

    uint32_t pkt[20];
    memset(pkt, 0, sizeof(pkt));
    pkt[1] = 0x00200000u; /* DC-S5 rear [•] AF Mode (KEY_FUNCTION_3) press */

    /* Blocked on MENU & PLAYBACK screens! */
    s5_key_test_set_screen(0x5020u, 1u, 0u, 1u, 1u, 0u, 1u);
    assert(s5_key_dispatch_pkt(pkt) == 0 && ctx_af.hits == 0u);
    s5_key_test_set_screen(0x1001u, 1u, 0u, 1u, 1u, 0u, 2u);
    assert(s5_key_dispatch_pkt(pkt) == 0 && ctx_af.hits == 0u);

    /* Fires on LIVEVIEW press, NOT on release edge */
    s5_key_test_set_screen(0x1001u, 1u, 0u, 1u, 1u, 0u, 1u);
    assert(s5_key_dispatch_pkt(pkt) == 1 && ctx_af.hits == 1u &&
           ctx_af.last_key_id == S5_KEY_ID_AF_MODE && ctx_af.last_ui_key == S5_UI_KEY_AF_MODE &&
           ctx_af.last_ev == S5_KEY_EV_PRESS);
    memset(pkt, 0, sizeof(pkt));
    pkt[3] = 0x00200000u; /* release edge only */
    assert(s5_key_dispatch_pkt(pkt) == 0 && ctx_af.hits == 1u);

    /* 4. REPEAT & RELEASE specific edge hooks */
    HostKeyTestCtx ctx_rel = { .ret_code = S5_KEY_CONSUME };
    S5KeyHookSpec sp_rel = {
        .plugin_fourcc = 0x54535431u, .key_id = S5_KEY_ID_AF_MODE,
        .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_RELEASE,
        .priority = 1, .ctx = &ctx_rel, .on_key = host_key_cb,
    };
    S5KeyHandle h_rel = s5_key_register(&sp_rel);
    assert(h_rel >= 0 && s5_key_dispatch_pkt(pkt) == 1 &&
           ctx_rel.hits == 1u && ctx_rel.last_ev == S5_KEY_EV_RELEASE);

    HostKeyTestCtx ctx_rep = { .ret_code = S5_KEY_CONSUME };
    S5KeyHookSpec sp_rep = {
        .plugin_fourcc = 0x54535431u, .key_id = S5_KEY_ID_UP,
        .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_REPEAT,
        .priority = 1, .ctx = &ctx_rep, .on_key = host_key_cb,
    };
    assert(s5_key_register(&sp_rep) >= 0);
    memset(pkt, 0, sizeof(pkt));
    pkt[2] = 0x00000004u; /* UP repeat */
    assert(s5_key_dispatch_pkt(pkt) == 1 && ctx_rep.hits == 1u && ctx_rep.last_ev == S5_KEY_EV_REPEAT);

    /* 5. Priority ordering & PASS -> CONSUME chaining */
    char shared_seq[16] = { 0 };
    uint32_t shared_len = 0u;
    HostKeyTestCtx c_hi = { .order_buf = shared_seq, .order_len = &shared_len, .tag = 'H', .ret_code = S5_KEY_PASS };
    HostKeyTestCtx c_lo = { .order_buf = shared_seq, .order_len = &shared_len, .tag = 'L', .ret_code = S5_KEY_CONSUME };
    s5_key_set_loading_owner(4);
    S5KeyHookSpec sp_lo = {
        .plugin_fourcc = 0x54535432u, .key_id = S5_KEY_ID_LENS_FN,
        .scope_mask = S5_KEY_SCOPE_ALL, .ev_mask = S5_KEY_EV_PRESS,
        .priority = 5, .ctx = &c_lo, .on_key = host_key_cb,
    };
    S5KeyHookSpec sp_hi = {
        .plugin_fourcc = 0x54535432u, .key_id = S5_KEY_ID_ANY,
        .scope_mask = S5_KEY_SCOPE_ALL, .ev_mask = S5_KEY_EV_PRESS,
        .priority = 20, .b1_mask = 0x00008000u, .ctx = &c_hi, .on_key = host_key_cb,
    };
    S5KeyHandle h_lo = s5_key_register(&sp_lo);
    S5KeyHandle h_hi = s5_key_register(&sp_hi);
    assert(h_lo >= 0 && h_hi >= 0);
    memset(pkt, 0, sizeof(pkt));
    pkt[5] = 0x00008000u; /* Lens Fn */
    assert(s5_key_dispatch_pkt(pkt) == 1 && strcmp(shared_seq, "HL") == 0 &&
           c_hi.hits == 1u && c_lo.hits == 1u && c_hi.last_key_id == S5_KEY_ID_LENS_FN);

    c_hi.ret_code = S5_KEY_CONSUME;
    pkt[5] = 0x00008000u; /* re-inject Lens Fn press (surgical consume cleared it above) */
    assert(s5_key_dispatch_pkt(pkt) == 1 && c_hi.hits == 2u && c_lo.hits == 1u && strcmp(shared_seq, "HLH") == 0);

    /* 6. Toggle active, unregister, S5_KEY_ID_ANY resolution & owner rollback */
    assert(s5_key_set_active(h_af, 0) == S5_OK);
    memset(pkt, 0, sizeof(pkt));
    pkt[1] = 0x00200000u;
    assert(s5_key_dispatch_pkt(pkt) == 0 && ctx_af.hits == 1u);
    assert(s5_key_set_active(h_af, 1) == S5_OK);
    assert(s5_key_dispatch_pkt(pkt) == 1 && ctx_af.hits == 2u);

    s5_key_release_owner(3);
    s5_key_set_loading_owner(-1);
    pkt[1] = 0x00200000u;
    assert(s5_key_dispatch_pkt(pkt) == 0 && ctx_af.hits == 2u);
    assert(s5_key_unregister(h_hi) == S5_OK);
    assert(s5_key_unregister(h_lo) == S5_OK);

    HostKeyTestCtx ctx_any = { .ret_code = S5_KEY_CONSUME };
    S5KeyHookSpec sp_any = {
        .plugin_fourcc = 0x54535433u, .key_id = S5_KEY_ID_ANY,
        .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_PRESS,
        .priority = 1, .ctx = &ctx_any, .on_key = host_key_cb,
    };
    S5KeyHandle h_any = s5_key_register(&sp_any);
    pkt[1] = 0x00200000u;
    assert(h_any >= 0 && s5_key_dispatch_pkt(pkt) == 1 &&
           ctx_any.last_key_id == S5_KEY_ID_AF_MODE && ctx_any.last_ui_key == S5_UI_KEY_AF_MODE);
    assert(s5_key_unregister(h_any) == S5_OK);

    /* 7. Surgical bit-level consume vs CONSUME_ALL */
    pkt[1] = 0x00200100u; /* AF Mode (0x00200000) + Half-Shutter S1 (0x00000100) */
    ctx_af.hits = 0u;
    ctx_af.ret_code = S5_KEY_CONSUME;
    S5KeyHookSpec sp_surg = {
        .plugin_fourcc = 0x54535434u, .key_id = S5_KEY_ID_AF_MODE,
        .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_PRESS,
        .priority = 5, .ctx = &ctx_af, .on_key = host_key_cb,
    };
    S5KeyHandle h_surg = s5_key_register(&sp_surg);
    assert(h_surg >= 0);
    /* Surgical consume clears AF Mode bit while leaving S1 intact and returning 0 */
    assert(s5_key_dispatch_pkt(pkt) == 0 && ctx_af.hits == 1u && pkt[1] == 0x00000100u);
    /* CONSUME_ALL drops the whole packet */
    pkt[1] = 0x00200100u;
    ctx_af.ret_code = S5_KEY_CONSUME_ALL;
    assert(s5_key_dispatch_pkt(pkt) == 1 && ctx_af.hits == 2u);
    assert(s5_key_unregister(h_surg) == S5_OK);

    /* 8. Long-press timer (pkt[0] = b0_held, pkt[1] = b0_trig) */
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x00200000u; /* held AF Mode */
    pkt[1] = 0x00200000u; /* trig AF Mode */
    HostKeyTestCtx ctx_lp = { .ret_code = S5_KEY_CONSUME };
    S5KeyHookSpec sp_lp = {
        .plugin_fourcc = 0x54535435u, .key_id = S5_KEY_ID_AF_MODE,
        .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_LONG_PRESS,
        .long_press_ms = 400u, .priority = 8, .ctx = &ctx_lp, .on_key = host_key_cb,
    };
    S5KeyHandle h_lp = s5_key_register(&sp_lp);
    assert(h_lp >= 0);
    assert(s5_key_dispatch_pkt(pkt) == 0 && ctx_lp.hits == 0u);
    s5_key_test_advance_ms(450u);
    pkt[1] = 0u; /* held continues */
    assert(s5_key_dispatch_pkt(pkt) == 1 && ctx_lp.hits == 1u);
    /* Re-dispatch while still held does not re-fire LONG_PRESS */
    assert(s5_key_dispatch_pkt(pkt) == 0 && ctx_lp.hits == 1u);
    assert(s5_key_unregister(h_lp) == S5_OK);

    s5_key_shutdown();
    assert(s5_key_has_active_hooks() == 0);
}

int main(void) {
    test_hook_engine();
    test_ui_framework();
    test_kv_service();
    test_devlink_and_ownership();
    test_heap_service();
    test_photo_pipeline_sdk();
    test_dir_list();
    test_key_service();
    printf("[PASS] Tier 1 Host Tests: Hook Engine (19/19, ABC*->AC*->C*, -7, -2) + UI Framework + KV A/B Store + DevLink PTP + Managed DRAM Heap + Photo Pipeline SDK + s5_dir_list + s5_key\n");
    return 0;
}
