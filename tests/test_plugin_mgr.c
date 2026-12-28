/* Tier 1 Host-Native End-to-End Tests for Reboot-to-Apply Plugin Manager:
 *   1. LIST.TXT parsing (BOM, active entries, `# disabled.s5p` entries, inline comments)
 *   2. Canonical sorting invariant:
 *        - Enabled plugins first, strictly preserving current load / relative order
 *        - Disabled plugins below enabled plugins, sorted alphabetically (A -> Z, case-insensitive)
 *   3. Persistent KV retention for disabled plugins across reboots (zero auto-prune!)
 *   4. Lazy auto-scan of A:\MODS\*.s5p upon entering Plugin Management (zero boot scan, 8.3 filter)
 *   5. One-click SET toggle ON/OFF:
 *        - Enabling moves plugin to the end of the enabled section (preserving existing enabled order)
 *        - Disabling moves plugin into the alphabetically sorted disabled section
 *        - Persists A:\MODS\LIST.TXT cleanly (reboot-to-apply)
 *   6. DIAL_L / DIAL_R reordering within the enabled section only (disabled plugins stay alphabetical)
 *   7. No-SD save failure retry + pre-poweroff LIST.TXT flush
 *   8. Reboot simulation verifying saved LIST.TXT order takes effect cleanly
 *   9. Boot with NO LIST.TXT -> auto-scan -> enable creates A:\MODS\LIST.TXT
 */
#define S5_HOST_TEST 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "s5_sdk.h"
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"
#include "s5_sched_abi.h"

/* ========================= Virtual SD & Firmware Stubs ========================= */
#define VSD_MAX_FILES 48u
#define VSD_FILE_CAP  32768u

typedef struct {
    int      used;
    char     path[64];
    uint8_t  data[VSD_FILE_CAP];
    uint32_t len;
} VsdFile;

static VsdFile  v_files[VSD_MAX_FILES];
static uint32_t v_fd_pos[VSD_MAX_FILES];
static int      v_sd_present = 1;
static uint32_t v_tick_ms = 100u;
static int      v_drive_a_present = 1;
volatile uint8_t  s5_var_osd_lang_id_mock = 6u;
volatile uint32_t s5_var_osd_ready_flag_mock = 1u;

static void vsd_reset(void) {
    memset(v_files, 0, sizeof(v_files));
    memset(v_fd_pos, 0, sizeof(v_fd_pos));
    v_sd_present = 1;
    v_drive_a_present = 1;
}

static int vsd_find(const char *path) {
    for (uint32_t i = 0u; i < VSD_MAX_FILES; ++i) {
        if (v_files[i].used && strcasecmp(v_files[i].path, path) == 0)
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

static void vsd_put(const char *path, const void *data, uint32_t len) {
    int idx = vsd_find_or_alloc(path);
    assert(idx >= 0 && len <= VSD_FILE_CAP);
    memcpy(v_files[idx].data, data, len);
    v_files[idx].len = len;
}

static const char *vsd_get_str(const char *path) {
    int idx = vsd_find(path);
    if (idx < 0) return NULL;
    assert(v_files[idx].len < VSD_FILE_CAP);
    v_files[idx].data[v_files[idx].len] = '\0';
    return (const char *)v_files[idx].data;
}

uint32_t s5_fw_fs_parse_path(const char *p, uint32_t *d, const char **r, uint16_t *f) { *d = 1u; *r = p; *f = 0u; return 0u; }
uint32_t s5_fw_fs_open(uint32_t d, uint32_t *fd, const char *r, uint32_t m) {
    (void)d;
    if (!v_sd_present) return 0xA406u;
    if (!v_drive_a_present && r && (r[0] == 'A' || r[0] == 'a')) return 0xA406u;
    int idx = vsd_find(r);
    if (m == S5_FS_MODE_READ) {
        if (idx < 0) return 0xA406u;
    } else if (m == S5_FS_MODE_CREATE) {
        if (idx >= 0) return 0xA405u;
        idx = vsd_find_or_alloc(r);
        if (idx < 0) return 0xA406u;
        v_files[idx].len = 0u;
    } else if (m == S5_FS_MODE_TRUNC) {
        idx = vsd_find_or_alloc(r);
        if (idx < 0) return 0xA406u;
        v_files[idx].len = 0u;
    } else {
        return 0xA403u;
    }
    v_fd_pos[idx] = 0u;
    *fd = (uint32_t)(idx + 1);
    return 0u;
}
uint32_t s5_fw_fs_write(uint32_t fd, const void *b, uint32_t fl, uint32_t l, uint32_t z, uint32_t *st) {
    (void)fl; (void)z;
    int idx = (int)fd - 1;
    assert(idx >= 0 && idx < (int)VSD_MAX_FILES && v_files[idx].used);
    assert(v_fd_pos[idx] + l <= VSD_FILE_CAP);
    memcpy(v_files[idx].data + v_fd_pos[idx], b, l);
    v_fd_pos[idx] += l;
    if (v_fd_pos[idx] > v_files[idx].len) v_files[idx].len = v_fd_pos[idx];
    st[0] = 0u; st[1] = l;
    return 0u;
}
uint32_t s5_fw_fs_read(uint32_t fd, void *b, uint32_t fl, uint32_t l, uint32_t z, uint32_t *st) {
    (void)fl; (void)z;
    int idx = (int)fd - 1;
    assert(idx >= 0 && idx < (int)VSD_MAX_FILES && v_files[idx].used);
    uint32_t rem = (v_fd_pos[idx] < v_files[idx].len) ? (v_files[idx].len - v_fd_pos[idx]) : 0u;
    uint32_t n = (l < rem) ? l : rem;
    if (n > 0u) memcpy(b, v_files[idx].data + v_fd_pos[idx], n);
    v_fd_pos[idx] += n;
    st[0] = 0u; st[1] = n;
    return 0u;
}
uint32_t s5_fw_fs_seek(uint32_t fd, uint32_t offset, uint32_t whence) {
    int idx = (int)fd - 1;
    assert(idx >= 0 && idx < (int)VSD_MAX_FILES && v_files[idx].used);
    int32_t soff = (int32_t)offset;
    int64_t np = (whence == 1u) ? (int64_t)soff :
                 (whence == 2u) ? (int64_t)v_fd_pos[idx] + soff :
                 (whence == 4u) ? (int64_t)v_files[idx].len + soff : -1;
    if (np < 0 || np > (int64_t)v_files[idx].len) return 0xA401u;
    v_fd_pos[idx] = (uint32_t)np;
    return 0u;
}
int32_t  s5_fw_fs_mkdir(const char *path) { (void)path; return 0; }
uint32_t s5_fw_fs_close(uint32_t fd, uint32_t fl) { (void)fd; (void)fl; return 0u; }
int32_t  s5_fw_fs_file_exists(const char *path) { return (v_sd_present && vsd_find(path) >= 0) ? 1 : 0; }
int32_t  s5_fw_fs_dir_exists(const char *path) { (void)path; return v_sd_present ? 1 : 0; }
int32_t  s5_fw_fs_unlink(const char *path) {
    int idx = vsd_find(path);
    if (idx < 0) return -1;
    v_files[idx].used = 0; v_files[idx].len = 0u;
    return 0;
}
uint32_t s5_fw_fs_get_size(uint32_t fd, uint64_t *out_sz) {
    int idx = (int)fd - 1;
    if (idx < 0 || idx >= (int)VSD_MAX_FILES || !v_files[idx].used) return 1u;
    *out_sz = v_files[idx].len;
    return 0u;
}

typedef struct {
    const char *pattern;
    uint16_t    flags;
    uint16_t    max_count;
    uint32_t    reserved;
    void       *cb;
    void       *cb_ctx;
} HostFindSpec;

uint32_t s5_fw_fs_find_first(uint32_t drv, void *spec_20b, uint32_t *out_handle,
                             void *out_entries, uint32_t *out_count,
                             void *reserved_zero, uint32_t *out_extra) {
    (void)drv; (void)out_entries; (void)reserved_zero;
    HostFindSpec *sp = (HostFindSpec *)spec_20b;
    *out_handle = 0x55AA0001u; *out_extra = 0u; *out_count = 0u;
    if (!v_sd_present) return 0xA406u;
    if (!v_drive_a_present && (sp->pattern[0] == 'A' || sp->pattern[0] == 'a')) return 0xA406u;
    size_t plen = strlen(sp->pattern);
    size_t pfx_len = plen - 3u;
    typedef int (*fw_cb_fn)(const uint8_t *raw128, const uintptr_t *info);
    fw_cb_fn cb = (fw_cb_fn)sp->cb;
    uintptr_t info[2] = { 0u, (uintptr_t)sp->cb_ctx };
    uint32_t emitted = 0u;
    for (uint32_t i = 0u; i < VSD_MAX_FILES; ++i) {
        if (!v_files[i].used) continue;
        if (strncasecmp(v_files[i].path, sp->pattern, pfx_len) != 0) continue;
        const char *rest = v_files[i].path + pfx_len;
        if (strchr(rest, '\\') != NULL) continue;
        uint8_t raw[128];
        memset(raw, 0, sizeof(raw));
        size_t blen = strlen(rest);
        if (blen > 12u) blen = 12u;
        memcpy(raw, rest, blen);
        size_t flen = strlen(v_files[i].path);
        if (flen > 63u) flen = 63u;
        memcpy(raw + 0x0Du, v_files[i].path, flen);
        raw[0x58u] = (uint8_t)S5_DIR_ATTR_ARCHIVE;
        emitted++;
        if (cb && cb(raw, info) == 0) break;
    }
    *out_count = emitted;
    return (emitted > 0u) ? 0u : 0xA508u;
}
uint32_t s5_fw_fs_find_close(uint32_t handle, uint32_t extra) { (void)handle; (void)extra; return 0u; }

void     s5_fw_dly_tsk(uint32_t ms) { v_tick_ms += ms; }
int32_t  s5_fw_rtos_dly_tsk(uint32_t ms) { v_tick_ms += ms; return 0; }
uint32_t s5_fw_fs_fstat_raw(uint32_t fd, void *stat_buf_576) { (void)fd; (void)stat_buf_576; return 1u; }
int32_t  s5_fw_icc_write(uint16_t ch, const void *b, uint32_t l, int32_t t) { (void)ch;(void)b;(void)l;(void)t; return 0; }
void     s5_fw_vg_seti(uint32_t p, int32_t v) { (void)p;(void)v; }
void     s5_fw_vg_setfv(uint32_t p, int32_t c, const uint32_t *v) { (void)p;(void)c;(void)v; }
int32_t  s5_fw_vg_geti(uint32_t p) { (void)p; return 0; }
void     s5_fw_vg_getfv(uint32_t p, int32_t c, uint32_t *v) { (void)p; if (v) memset(v, 0, (size_t)c * 4u); }
void     s5_fw_vg_clear(int32_t x, int32_t y, int32_t w, int32_t h) { (void)x;(void)y;(void)w;(void)h; }
void     s5_fw_commit_ui(void) {}
uint32_t s5_fw_sys_tick_ms(void) { return v_tick_ms; }
uint32_t s5_fw_get_ms_tick(void) { return v_tick_ms; }
void     s5_fw_get_systime(uint32_t *out) { if (out) { out[0] = v_tick_ms; out[1] = 0u; } }
uint32_t s5_fw_egl_query_surface(uint32_t d, uint32_t s, uint32_t a, int32_t *v) { (void)d;(void)s;(void)a; if (v) *v = 0; return 1u; }
uint32_t s5_fw_vg_create_paint(void) { return 1u; }
void     s5_fw_vg_destroy_paint(uint32_t p) { (void)p; }
void     s5_fw_vg_set_param_fv(uint32_t o, uint32_t p, int32_t c, const uint32_t *v) { (void)o;(void)p;(void)c;(void)v; }
void     s5_fw_vg_set_paint(uint32_t p, uint32_t m) { (void)p;(void)m; }
uint32_t s5_fw_vg_create_path(int32_t f, uint32_t dt, float sc, float bi, int32_t sc2, int32_t cc, uint32_t cap) { (void)f;(void)dt;(void)sc;(void)bi;(void)sc2;(void)cc;(void)cap; return 1u; }
void     s5_fw_vg_destroy_path(uint32_t p) { (void)p; }
void     s5_fw_vg_append_path_data(uint32_t p, int32_t ns, const uint8_t *s, const void *d) { (void)p;(void)ns;(void)s;(void)d; }
void     s5_fw_vg_draw_path(uint32_t p, uint32_t m) { (void)p;(void)m; }
void     s5_fw_vg_set_i(uint32_t t, int32_t v) { (void)t;(void)v; }
int32_t  s5_fw_vg_get_i(uint32_t t) { (void)t; return 0; }
void     s5_fw_vg_load_identity(void) {}
uint32_t s5_fw_vg_get_error(void) { return 0u; }
void     s5_fw_vg_flush(void) {}
void     s5_fw_vg_finish(void) {}
uint32_t s5_fw_vg_create_image(uint32_t f, int32_t w, int32_t h, uint32_t q) { (void)f;(void)w;(void)h;(void)q; return 1u; }
void     s5_fw_vg_destroy_image(uint32_t i) { (void)i; }
void     s5_fw_vg_image_sub_data(uint32_t i, const void *d, int32_t s, uint32_t f, int32_t x, int32_t y, int32_t w, int32_t h) { (void)i;(void)d;(void)s;(void)f;(void)x;(void)y;(void)w;(void)h; }
void     s5_fw_vg_draw_image(uint32_t i) { (void)i; }
void     s5_fw_vg_translate(uint32_t x, uint32_t y) { (void)x;(void)y; }
uint32_t s5_fw_alloc_dram_pool(uint32_t *out_va, uint32_t size, uint32_t align) { (void)out_va;(void)size;(void)align; return 1u; }
uint32_t s5_fw_free_dram_pool(uint32_t va) { (void)va; return 0u; }
void     s5_fw_sha256_init(void *c) { (void)c; }
void     s5_fw_sha256_update(void *c, const void *d, uint32_t l) { (void)c;(void)d;(void)l; }
void     s5_fw_sha256_final(void *c, uint8_t *o) { (void)c; memset(o, 0, 32u); }
void     s5_fw_sha256(const void *d, uint32_t l, uint8_t *o) { (void)d;(void)l; memset(o, 0, 32u); }
void     s5_fw_hw_reboot(void) {}
void     s5_fw_wfi(void) {}
void     s5_fw_icache_inv(void) {}
void     s5_fw_dcache_clean_range(uint32_t a, uint32_t b) { (void)a;(void)b; }
void     s5_fw_dcache_clean_inv_range(uint32_t a, uint32_t b) { (void)a;(void)b; }
void     s5_ui_render_reset(void) {}
void     s5_ui_render_shutdown(void) {}
void     s5_ui_ensure_cjk_font(void) {}
void     s5_ui_gfx_fill_rrect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t rgba8) { (void)x;(void)y;(void)w;(void)h;(void)r;(void)rgba8; }
void     s5_ui_gfx_draw_text(int32_t x, int32_t y, uint8_t s, uint8_t c, const char *u) { (void)x;(void)y;(void)s;(void)c;(void)u; }
int32_t  s5_ui_gfx_measure_text(uint8_t s, const char *u) { (void)s; return u ? (int32_t)strlen(u) * 8 : 0; }
int      s5_ui_is_rendering(void) { return 0; }
int      s5_ui_render_check_truncated(uint8_t f, int hl2, int sc, const char *l, const char *v, int *ol, int *ov) {
    (void)f;(void)hl2;(void)sc;(void)l;(void)v;
    if (ol) *ol = 0;
    if (ov) *ov = 0;
    return 0;
}

/* ========================= Synthetic S5P3 Builder ========================= */
static void put_valid_s5p(const char *path) {
    uint8_t buf[sizeof(S5PluginHeader) + 32u];
    memset(buf, 0, sizeof(buf));
    uint8_t *payload = buf + sizeof(S5PluginHeader);
    for (uint32_t i = 0u; i < 32u; ++i) payload[i] = (uint8_t)(0xA0u + i);
    S5PluginHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic        = S5_PLUGIN_HDR_MAGIC;
    hdr.abi_major    = S5_PLUGIN_ABI_MAJOR;
    hdr.entry_off    = 1u;
    hdr.payload_size = 32u;
    hdr.bss_size     = 64u;
    hdr.reloc_count  = 0u;
    hdr.crc32        = ~s5_crc32_update(0xFFFFFFFFu, payload, 32u);
    memcpy(buf, &hdr, sizeof(hdr));
    vsd_put(path, buf, (uint32_t)sizeof(buf));
}

/* ========================= Synthetic Mock Plugins ========================= */
static int32_t s_a_val = 10;
static int     s_a_cfg_ready = 0;
static int32_t a_get(void *ctx) { (void)ctx; return s_a_val; }
static void    a_set(void *ctx, int32_t v) { (void)ctx; s_a_val = v; }

static int mod_a_reg(const S5PluginCtx *ctx) {
    (void)ctx;
    s_a_val = 10;
    s_a_cfg_ready = 0;
    S5UiHandle tab = s5_ui_add_l1_tab("TabA", 0x41414141u);
    assert(tab >= 0);
    static const S5UiItemSpec it = {
        .plugin_fourcc = 0x41414141u, .item_id = 1u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "A Val",
        .int_min = 0, .int_max = 100, .int_step = 1,
        .get_val = a_get, .set_val = a_set,
    };
    assert(s5_ui_register_item(tab, &it) >= 0);
    return 0;
}
static void mod_a_cfg(const S5PluginCtx *ctx) { (void)ctx; s_a_cfg_ready++; }
static const S5PluginDesc g_desc_a = {
    .magic = S5_PLUGIN_DESC_MAGIC, .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "mod_a", .flags = S5_PLG_FLAG_NONE,
    .on_register = mod_a_reg, .on_config_ready = mod_a_cfg, .on_deinit = 0,
};

static int mod_z_reg(const S5PluginCtx *ctx) {
    (void)ctx;
    assert(s5_ui_add_l1_tab("TabZ", 0x5A5A5A5Au) >= 0);
    return 0;
}
static const S5PluginDesc g_desc_z = {
    .magic = S5_PLUGIN_DESC_MAGIC, .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "mod_z", .flags = S5_PLG_FLAG_NONE,
    .on_register = mod_z_reg, .on_config_ready = 0, .on_deinit = 0,
};

static int mod_d_reg(const S5PluginCtx *ctx) {
    (void)ctx;
    assert(s5_ui_add_l1_tab("TabD", 0x44444444u) >= 0);
    return 0;
}
static const S5PluginDesc g_desc_d = {
    .magic = S5_PLUGIN_DESC_MAGIC, .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "mod_d", .flags = S5_PLG_FLAG_NONE,
    .on_register = mod_d_reg, .on_config_ready = 0, .on_deinit = 0,
};

static int mod_noop_reg(const S5PluginCtx *ctx) { (void)ctx; return 0; }
static const S5PluginDesc g_desc_noop = {
    .magic = S5_PLUGIN_DESC_MAGIC, .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "noop", .flags = S5_PLG_FLAG_NONE,
    .on_register = mod_noop_reg, .on_config_ready = 0, .on_deinit = 0,
};

static unsigned pin_registered, pin_stopped;
static int pin_fail;
static void pin_handler(void) {}
static void pin_orig(void) {}
static void *pin_next;
static S5HookId pin_id;
static uint32_t pin_word;
static const S5ResidentHook pin_binding = {
    0x0734cbd8u, 0x41f0e92du, S5_HOOK_KIND_INLINE, (void *)pin_handler,
    &pin_next, &pin_id, &pin_word
};
static int pin_register(const S5PluginCtx *ctx) {
    assert(ctx->abi_minor >= S5_PLG_REBOOT_ONLY_MIN_MINOR);
    ++pin_registered;
    pin_next = (void *)pin_orig;
    pin_id = S5_HOOK_INVALID_ID;
    pin_word = 0;
    assert(s5_hook_bind_resident(&pin_binding) == S5_HOOK_OK);
    S5HookId first = pin_id;
    assert(pin_word && pin_next == (void *)pin_orig);
    assert(s5_hook_bind_resident(&pin_binding) == S5_HOOK_OK);
    assert(pin_id == first && s5_hook_active_count() == 1u);
    assert(s5_hook_remove(pin_id) == S5_HOOK_ERR_CONFLICT);
    void *next = (void *)pin_orig;
    S5HookId id;
    assert(s5_hook_inline(0x0734cc00u, (void *)pin_handler, &id, &next) == S5_HOOK_ERR_CONFLICT);
    S5ResidentHook bad = pin_binding;
    bad.stock ^= 1;
    assert(s5_hook_bind_resident(&bad) == S5_HOOK_ERR_CONFLICT);
    bad = pin_binding;
    bad.target += 2;
    assert(s5_hook_bind_resident(&bad) == S5_HOOK_ERR_INVAL);
    bad = pin_binding;
    bad.next_slot = &next;
    assert(s5_hook_bind_resident(&bad) == S5_HOOK_ERR_CONFLICT);
    pin_next = (void *)pin_handler;
    assert(s5_hook_bind_resident(&pin_binding) == S5_HOOK_ERR_CONFLICT);
    pin_next = (void *)pin_orig;
    return pin_fail;
}
static void pin_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    assert(reason == S5_DEINIT_POWER_OFF);
    ++pin_stopped;
}
static const S5PluginDesc g_desc_pin = {
    .magic = S5_PLUGIN_DESC_MAGIC, .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "pin", .flags = S5_PLG_FLAG_REBOOT_ONLY,
    .on_register = pin_register, .on_deinit = pin_deinit,
};

static const S5PluginDesc *host_plugin_resolver(const char *name, uint32_t load_base) {
    (void)load_base;
    if (strcasecmp(name, "pin.s5p") == 0) return &g_desc_pin;
    if (strcasecmp(name, "mod_a.s5p") == 0) return &g_desc_a;
    if (strcasecmp(name, "mod_z.s5p") == 0) return &g_desc_z;
    if (strcasecmp(name, "mod_d.s5p") == 0) return &g_desc_d;
    return &g_desc_noop;
}

static void boot_core_subsystems(void) {
    s5_hook_init();
    s5_heap_init();
    s5_ui_init();
    s5_kv_init(0u);
    s5_photo_init();
    s5_key_init();
    s5_net_init();
    s5_sched_init();
    s5_service_init();
    s5_plugin_mgr_init();
    s5_plugin_host_set_resolver(host_plugin_resolver);
}

static void assert_catalog_order(const char *const *expected_names,
                                 const uint8_t *expected_en,
                                 uint32_t n) {
    assert(s5_plugin_catalog_count() == n);
    for (uint32_t i = 0u; i < n; ++i) {
        S5PluginCatalogEntry ce;
        assert(s5_plugin_catalog_get(i, &ce) == S5_OK);
        assert(strcasecmp(ce.name, expected_names[i]) == 0);
        assert(ce.enabled == expected_en[i]);
    }
}

static int32_t mock_hotrun_fn(S5HotRunCtx *ctx, uint32_t load_base) {
    assert(ctx && ctx->abi_major == S5_PLUGIN_ABI_MAJOR);
    assert(load_base >= S5_PLUGIN_ARENA_ADDR);
    ctx->out_str(ctx, "arg=");
    ctx->out_str(ctx, ctx->arg);
    ctx->out_str(ctx, " n=");
    ctx->out_u32(ctx, 12345u);
    ctx->out_str(ctx, " h=");
    ctx->out_hex(ctx, 0xCAFEBABEu);
    return 42;
}

static uint32_t build_s5p_buf(uint8_t *buf, uint32_t flags, uint32_t reloc_off, int with_reloc) {
    memset(buf, 0, sizeof(S5PluginHeader) + 32u + 4u);
    uint8_t *payload = buf + sizeof(S5PluginHeader);
    for (uint32_t i = 0u; i < 32u; ++i) payload[i] = (uint8_t)(0xB0u + i);
    uint32_t reloc_cnt = with_reloc ? 1u : 0u;
    if (with_reloc) memcpy(payload + 32u, &reloc_off, 4u);
    uint32_t body_len = 32u + reloc_cnt * 4u;
    S5PluginHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic        = S5_PLUGIN_HDR_MAGIC;
    hdr.abi_major    = S5_PLUGIN_ABI_MAJOR;
    hdr.entry_off    = 1u;
    hdr.payload_size = 32u;
    hdr.bss_size     = 64u;
    hdr.reloc_count  = reloc_cnt;
    hdr.crc32        = ~s5_crc32_update(0xFFFFFFFFu, payload, body_len);
    hdr.flags        = flags;
    memcpy(buf, &hdr, sizeof(hdr));
    return (uint32_t)sizeof(S5PluginHeader) + body_len;
}

static void test_reboot_only(void) {
    uint8_t buf[sizeof(S5PluginHeader) + 36u];
    uint32_t len = build_s5p_buf(buf, 0u, 0u, 0);
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        int cold = scenario & 1u, fail = !!(scenario & 2u);
        pin_fail = -fail;
        vsd_reset();
        pin_registered = pin_stopped = 0;
        boot_core_subsystems();
        if (cold) {
            put_valid_s5p("A:\\MODS\\pin.s5p");
            vsd_put("A:\\MODS\\LIST.TXT", "pin.s5p\n", 8u);
            assert(s5_plugin_mgr_load_list() == 1 - fail);
        } else {
            int expected = fail ? (int)S5_PLG_ERR_INIT : S5_OK;
            assert(s5_plugin_hot_load("pin.s5p", buf, len, NULL, NULL, NULL) == expected);
        }
        assert(pin_registered == 1u);
        assert(g_plugin_ledger.loaded_count == (uint32_t)!fail);
        const S5PluginRecord *rec = &g_plugin_ledger.records[0];
        assert(rec->load_base && rec->status == (fail ? S5_PLG_ERR_INIT : S5_PLG_OK));
        assert(s5_plugin_find_owner_by_pc(rec->load_base) == 0);
        assert(s5_hook_active_count() == (uint32_t)!fail);
        assert(s5_plugin_mgr_load_list() == S5_ERR_BUSY);
        assert(s5_hook_bind_resident(&pin_binding) == S5_HOOK_ERR_CONFLICT);
        uint32_t avail = s5_plugin_arena_free_bytes();
        if (!fail) {
            void *other = (void *)pin_orig;
            S5HookId id;
            assert(s5_hook_inline(pin_binding.target, (void *)pin_orig, &id, &other) ==
                   S5_HOOK_ERR_CONFLICT);
        } else {
            /* Even after partial rollback a PC may still be in entry B.
             * One of the 128 low-domain trampoline slots must stay reserved. */
            static void *links[128];
            static S5HookId ids[128];
            for (unsigned j = 0; j < 128; ++j) {
                links[j] = (void *)pin_orig;
                int rc = s5_hook_inline(0x07350000u + j * 16u, (void *)pin_handler, &ids[j], &links[j]);
                assert(j == 127 ? rc == S5_HOOK_ERR_FULL : rc == S5_HOOK_OK);
            }
            for (unsigned j = 0; j < 127; ++j) assert(s5_hook_remove(ids[j]) == S5_HOOK_OK);
            s5_hook_set_loading_owner(0);
            assert(s5_hook_bind_resident(&pin_binding) == S5_HOOK_ERR_CONFLICT);
            s5_hook_set_loading_owner(-1);
        }
        /* The restriction is per instance. Ordinary plugins can still be replaced. */
        for (int i = 0; i < 2; ++i)
            assert(s5_plugin_hot_load("free.s5p", buf, len, NULL, NULL, NULL) == S5_OK);
        assert(s5_plugin_unload("free.s5p") == S5_OK);
        assert(s5_plugin_arena_free_bytes() == avail);
        static S5PluginLedger before;
        memcpy(&before, &g_plugin_ledger, sizeof(before));
        for (int i = 0; i < 2; ++i) {
            assert(s5_plugin_unload("PIN.S5P") == S5_ERR_BUSY);
            assert(s5_plugin_hot_load("pin.s5p", buf, len, NULL, NULL, NULL) == S5_ERR_BUSY);
            assert(memcmp(&before, &g_plugin_ledger, sizeof(before)) == 0);
            assert(pin_stopped == 0 && pin_registered == 1u);
            assert(s5_plugin_arena_free_bytes() == avail);
        }
        if (!fail) {
            assert(s5_plugin_catalog_set_enabled("pin.s5p", 0) >= 0);
            assert(s5_plugin_catalog_needs_reboot());
        }
        assert(s5_plugin_unload("pin.s5p") == S5_ERR_BUSY);
        s5_plugin_deinit_all(S5_DEINIT_POWER_OFF);
        s5_plugin_deinit_all(S5_DEINIT_POWER_OFF);
        assert(pin_stopped == (unsigned)!fail);
        assert(s5_plugin_hot_load("pin.s5p", buf, len, NULL, NULL, NULL) == S5_ERR_BUSY);
        s5_hook_remove_all_poweroff();
        assert(!s5_hook_active_count() && pin_next == (void *)pin_orig);
        assert(s5_plugin_arena_free_bytes() == avail);
        assert(s5_plugin_unload("pin.s5p") == S5_ERR_BUSY);
        s5_hook_remove_all();
        s5_ui_shutdown();
        s5_kv_shutdown();
        s5_heap_shutdown();
    }
    puts("[PASS] Reboot-only lifecycle: cold, hot, rollback, busy, ordinary sibling and shutdown");
}

int main(void) {
    test_reboot_only();
    vsd_reset();

    /* Prepare virtual SD with valid .s5p binaries + an invalid LFN & non-.s5p file */
    put_valid_s5p("A:\\MODS\\mod_z.s5p");
    put_valid_s5p("A:\\MODS\\mod_a.s5p");
    put_valid_s5p("A:\\MODS\\mod_m.s5p");
    put_valid_s5p("A:\\MODS\\mod_b.s5p");
    put_valid_s5p("A:\\MODS\\mod_d.s5p");
    put_valid_s5p("A:\\MODS\\mod_c.s5p");
    vsd_put("A:\\MODS\\longfilename.s5p", "bad", 3u);
    vsd_put("A:\\MODS\\readme.txt", "hi", 2u);

    /* Pre-populate KV on SD for BOTH enabled mod_a AND disabled mod_b! */
    boot_core_subsystems();
    S5KvHandle ka = s5_kv_open_internal("mod_a.s5p", 0u);
    S5KvHandle kb = s5_kv_open_internal("mod_b.s5p", 0u);
    assert(ka != S5_KV_INVALID_HANDLE && kb != S5_KV_INVALID_HANDLE);
    assert(s5_kv_set_i32(ka, "_ui.1", 42) == S5_KV_OK);
    assert(s5_kv_set_i32(kb, "_ui.2", 77) == S5_KV_OK);
    assert(s5_kv_set_str(kb, "custom_note", "preserved!") == S5_KV_OK);
    assert(s5_kv_flush() == S5_KV_OK);

    /* Deliberately interleaved & non-alphabetical LIST.TXT:
     *   - Active: mod_z.s5p BEFORE mod_a.s5p (must preserve Z -> A load order!)
     *   - Disabled: # mod_m.s5p BEFORE # mod_b.s5p (must sort alphabetically B -> M!) */
    const char *list_txt =
        "\xEF\xBB\xBF# Header comment\n"
        "# mod_m.s5p  # disabled M before active\n"
        "mod_z.s5p  # active Z first\n"
        "# mod_b.s5p\n"
        "mod_a.s5p\n";
    vsd_put("A:\\MODS\\LIST.TXT", list_txt, (uint32_t)strlen(list_txt));

    /* ---- Test 1: Boot Load + Canonical Sorting + Persistent KV Retention ---- */
    boot_core_subsystems();
    int loaded = s5_plugin_mgr_load_list();
    assert(loaded == 2);
    assert(g_kv_state.pruned_mods == 0u);
    assert(s5_plugin_catalog_needs_reboot() == 0);
    {
        const char *const exp_names[4] = { "mod_z.s5p", "mod_a.s5p", "mod_b.s5p", "mod_m.s5p" };
        const uint8_t     exp_en[4]    = { 1u, 1u, 0u, 0u };
        assert_catalog_order(exp_names, exp_en, 4u);
    }

    s5_ui_finalize_boot();
    s5_plugin_notify_config_ready();

    /* Verify mod_a KV replayed and disabled mod_b KV STILL intact! */
    assert(s_a_val == 42 && s_a_cfg_ready == 1);
    kb = s5_kv_open_internal("mod_b.s5p", 0u);
    int32_t b_saved = 0;
    char note_buf[32] = { 0 };
    assert(s5_kv_get_i32(kb, "_ui.2", &b_saved) == S5_KV_OK && b_saved == 77);
    assert(s5_kv_get_str(kb, "custom_note", note_buf, sizeof(note_buf), NULL) == S5_KV_OK);
    assert(strcmp(note_buf, "preserved!") == 0);

    /* ---- Test 2: Enter Plugin Management -> Lazy Auto-Scan Sorts Disabled Tail A -> Z ---- */
    s5_ui_open(S5_UI_PAGE_ROOT);
    S5UiRailView rv;
    s5_ui_get_rail_view(&rv);
    assert(rv.l1_count == 4u);
    assert(strcmp(s5_ui_get_page_title(rv.l1_ids[0]), "TabZ") == 0);
    assert(strcmp(s5_ui_get_page_title(rv.l1_ids[1]), "TabA") == 0);
    assert(strcmp(s5_ui_get_page_title(rv.l1_ids[2]), "全局设置") == 0);
    assert(strcmp(s5_ui_get_page_title(rv.l1_ids[3]), "网络") == 0);

    /* Navigate to L1 -> 全局设置 -> L2 插件管理 -> LIST */
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    s5_ui_get_rail_view(&rv);
    assert(strcmp(s5_ui_get_page_title(rv.active_l1), "全局设置") == 0);
    assert(strcmp(s5_ui_get_page_title(rv.active_l2), "插件管理") == 0);

    /* Safepoint auto-scans A:\MODS\*.s5p -> adds mod_c & mod_d in alphabetical disabled tail */
    s5_ui_on_poll_tick(20u);
    {
        const char *const exp_names[6] = {
            "mod_z.s5p", "mod_a.s5p",
            "mod_b.s5p", "mod_c.s5p", "mod_d.s5p", "mod_m.s5p"
        };
        const uint8_t exp_en[6] = { 1u, 1u, 0u, 0u, 0u, 0u };
        assert_catalog_order(exp_names, exp_en, 6u);
    }

    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L1 -> L2 */
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L2 -> LIST */
    assert(s5_ui_collect_visible_items(s5_ui_get_current_page(), 0, S5_UI_MAX_ITEMS) == 6u);

    /* DISP opens detail dialog on mod_z.s5p */
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(s5_ui_is_dialog_open() == 1);
    assert(strcmp(s5_ui_get_active_dialog()->title, "mod_z.s5p") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* dismiss */
    assert(s5_ui_is_dialog_open() == 0);

    /* ---- Test 3: Enable Disabled Plugin (mod_d.s5p at row 4) -> Moves to End of Enabled Section ---- */
    for (int k = 0; k < 4; ++k) assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1); /* cursor = 4 (mod_d) */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* Enable mod_d.s5p -> jumps to row 2! */
    {
        const char *const exp_names[6] = {
            "mod_z.s5p", "mod_a.s5p", "mod_d.s5p",
            "mod_b.s5p", "mod_c.s5p", "mod_m.s5p"
        };
        const uint8_t exp_en[6] = { 1u, 1u, 1u, 0u, 0u, 0u };
        assert_catalog_order(exp_names, exp_en, 6u);
    }
    uint32_t cur = 0u;
    s5_ui_get_nav_view(&cur, 0, 0, 0);
    assert(cur == 2u); /* Cursor tracked mod_d.s5p to row 2! */
    assert(s5_plugin_catalog_needs_reboot() == 1);
    assert(g_plugin_ledger.loaded_count == 2u); /* No risky live load; reboot-to-apply! */
    S5UiHandle vis[16];
    uint32_t vcnt = s5_ui_collect_visible_items(s5_ui_get_current_page(), vis, 16u);
    assert(vcnt == 6u);
    char val_buf[32];
    int is_act = 0;
    s5_ui_format_item_value(vis[2], val_buf, sizeof(val_buf), &is_act);
    assert(strcmp(val_buf, "待重启启用") == 0 && is_act == 1);

    /* Safepoint saves LIST.TXT immediately after toggle */
    s5_ui_on_poll_tick(20u);
    const char *saved_list = vsd_get_str("A:\\MODS\\LIST.TXT");
    assert(saved_list != NULL);
    const char *pz = strstr(saved_list, "\nmod_z.s5p\n");
    const char *pa = strstr(saved_list, "\nmod_a.s5p\n");
    const char *pd = strstr(saved_list, "\nmod_d.s5p\n");
    const char *pb = strstr(saved_list, "\n# mod_b.s5p\n");
    assert(pz && pa && pd && pb && pz < pa && pa < pd && pd < pb);

    /* ---- Test 4: Disable Enabled Plugin (mod_z.s5p at row 0) -> Sorts Into Disabled Tail A -> Z ---- */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1); /* row 1: mod_a */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1); /* row 0: mod_z */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* Disable mod_z.s5p -> moves to row 5 (after mod_m)! */
    {
        const char *const exp_names[6] = {
            "mod_a.s5p", "mod_d.s5p",
            "mod_b.s5p", "mod_c.s5p", "mod_m.s5p", "mod_z.s5p"
        };
        const uint8_t exp_en[6] = { 1u, 1u, 0u, 0u, 0u, 0u };
        assert_catalog_order(exp_names, exp_en, 6u);
    }
    s5_ui_get_nav_view(&cur, 0, 0, 0);
    assert(cur == 5u);
    vcnt = s5_ui_collect_visible_items(s5_ui_get_current_page(), vis, 16u);
    assert(vcnt == 6u);
    s5_ui_format_item_value(vis[5], val_buf, sizeof(val_buf), &is_act);
    assert(strcmp(val_buf, "待重启关闭") == 0 && is_act == 0);
    s5_ui_on_poll_tick(20u);

    /* ---- Test 5: DIAL_L / DIAL_R Reorders Enabled Section ONLY (Disabled Tail Immutable!) ---- */
    /* Currently on row 5 (disabled mod_z.s5p): DIAL_L MUST NOT move it! */
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_L) == 1);
    assert(s5_plugin_catalog_find("mod_z.s5p") == 5);

    /* Move up to row 1 (enabled mod_d.s5p): DIAL_R MUST NOT cross into disabled row 2! */
    for (int k = 0; k < 4; ++k) assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1); /* cursor = 1 (mod_d) */
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_R) == 1);
    assert(s5_plugin_catalog_find("mod_d.s5p") == 1);

    /* DIAL_L moves enabled mod_d.s5p to row 0 (ahead of mod_a.s5p)! */
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_L) == 1);
    {
        const char *const exp_names[6] = {
            "mod_d.s5p", "mod_a.s5p",
            "mod_b.s5p", "mod_c.s5p", "mod_m.s5p", "mod_z.s5p"
        };
        const uint8_t exp_en[6] = { 1u, 1u, 0u, 0u, 0u, 0u };
        assert_catalog_order(exp_names, exp_en, 6u);
    }
    s5_ui_get_nav_view(&cur, 0, 0, 0);
    assert(cur == 0u);

    /* ---- Test 6: No-SD Save Failure Retains Retry Flag -> Reinsert SD + Pre-Poweroff Flush Succeeds ---- */
    v_sd_present = 0;
    v_tick_ms += 700u;
    s5_ui_on_poll_tick(700u); /* Debounced reorder save fails because SD is absent -> sets retry flag! */
    /* Reinsert SD, close menu & invoke pre-poweroff flush -> retries & persists exact new order! */
    v_sd_present = 1;
    s5_ui_close(1);
    s5_ui_flush_pre_poweroff();

    /* Verify pre-poweroff flush persisted exact new order: mod_d -> mod_a -> # mod_b -> # mod_c -> # mod_m -> # mod_z */
    saved_list = vsd_get_str("A:\\MODS\\LIST.TXT");
    pd = strstr(saved_list, "\nmod_d.s5p\n");
    pa = strstr(saved_list, "\nmod_a.s5p\n");
    pb = strstr(saved_list, "\n# mod_b.s5p\n");
    pz = strstr(saved_list, "\n# mod_z.s5p\n");
    assert(pd && pa && pb && pz && pd < pa && pa < pb && pb < pz);

    /* ---- Test 7: Simulated Reboot Loads Saved LIST.TXT in Exact New Order + Preserves Disabled KV ---- */
    s5_plugin_deinit_all(S5_DEINIT_UNLOAD);
    s5_ui_shutdown();
    s5_kv_shutdown();
    s5_heap_shutdown();

    boot_core_subsystems();
    assert(s5_plugin_mgr_load_list() == 2);
    assert(strcasecmp(g_plugin_ledger.records[0].name, "mod_d.s5p") == 0);
    assert(strcasecmp(g_plugin_ledger.records[1].name, "mod_a.s5p") == 0);
    assert(s5_plugin_catalog_needs_reboot() == 0);
    {
        const char *const exp_names[6] = {
            "mod_d.s5p", "mod_a.s5p",
            "mod_b.s5p", "mod_c.s5p", "mod_m.s5p", "mod_z.s5p"
        };
        const uint8_t exp_en[6] = { 1u, 1u, 0u, 0u, 0u, 0u };
        assert_catalog_order(exp_names, exp_en, 6u);
    }
    s5_ui_finalize_boot();
    s5_plugin_notify_config_ready();
    assert(s_a_val == 42 && s_a_cfg_ready == 1);
    kb = s5_kv_open_internal("mod_b.s5p", 0u);
    b_saved = 0;
    assert(s5_kv_get_i32(kb, "_ui.2", &b_saved) == S5_KV_OK && b_saved == 77);

    /* ---- Test 8: Boot With NO LIST.TXT -> Auto-Scan Sorts A -> Z -> Enable Creates LIST.TXT ---- */
    vsd_reset();
    put_valid_s5p("A:\\MODS\\mod_z.s5p");
    put_valid_s5p("A:\\MODS\\mod_a.s5p");
    boot_core_subsystems();
    assert(s5_plugin_mgr_load_list() == 0);
    assert(g_plugin_ledger.list_found == 0u && s5_plugin_catalog_count() == 0u);
    s5_ui_finalize_boot();
    assert(s5_plugin_catalog_scan_sd() == 2);
    {
        const char *const exp_names[2] = { "mod_a.s5p", "mod_z.s5p" };
        const uint8_t     exp_en[2]    = { 0u, 0u };
        assert_catalog_order(exp_names, exp_en, 2u);
    }
    assert(s5_plugin_catalog_set_enabled("mod_z.s5p", 1) == 0);
    assert(s5_plugin_list_save() == S5_OK);
    assert(g_plugin_ledger.list_found == 1u);
    saved_list = vsd_get_str("A:\\MODS\\LIST.TXT");
    assert(saved_list && strstr(saved_list, "\nmod_z.s5p\n") != NULL);
    assert(strstr(saved_list, "\n# mod_a.s5p\n") != NULL);

    /* ---- Test 9: 32 Disabled Comments Before Active Plugins + 24-Plugin Enable Cap ---- */
    vsd_reset();
    put_valid_s5p("A:\\MODS\\act1.s5p");
    put_valid_s5p("A:\\MODS\\act2.s5p");
    {
        char big_list[1024];
        size_t lp = 0u;
        for (int i = 0; i < 32; ++i)
            lp += (size_t)snprintf(big_list + lp, sizeof(big_list) - lp, "# dis%02d.s5p\n", i);
        /* Case-insensitive duplicates + active plugins after 32 disabled lines! */
        lp += (size_t)snprintf(big_list + lp, sizeof(big_list) - lp,
                               "act1.s5p\nACT1.S5P\nact2.s5p\n");
        vsd_put("A:\\MODS\\LIST.TXT", big_list, (uint32_t)lp);
    }
    boot_core_subsystems();
    assert(s5_plugin_mgr_load_list() == 2);
    assert(s5_plugin_catalog_count() == S5_PLUGIN_CATALOG_MAX);
    /* Active plugins MUST NOT be dropped by 32 prior disabled comments! */
    assert(s5_plugin_catalog_find("act1.s5p") == 0);
    assert(s5_plugin_catalog_find("act2.s5p") == 1);
    assert(s5_plugin_list_save() == S5_OK);
    saved_list = vsd_get_str("A:\\MODS\\LIST.TXT");
    assert(strstr(saved_list, "\nact1.s5p\n") != NULL && strstr(saved_list, "\nact2.s5p\n") != NULL);

    /* Enable 22 more plugins to reach 24 cap, then 25th MUST return S5_ERR_BUSY! */
    for (unsigned i = 0u; i < 22u; ++i) {
        char nm[32];
        snprintf(nm, sizeof(nm), "dis%02u.s5p", i);
        assert(s5_plugin_catalog_set_enabled(nm, 1) >= 0);
    }
    assert(s5_plugin_catalog_set_enabled("dis22.s5p", 1) == S5_ERR_BUSY);

    /* ---- Test 10: Boot-Failed Plugin (ERR_CRC) Status + 0/1-Plugin Boundaries ---- */
    vsd_reset();
    {
        uint8_t bad[sizeof(S5PluginHeader) + 32u];
        memset(bad, 0, sizeof(bad));
        S5PluginHeader bh;
        memset(&bh, 0, sizeof(bh));
        bh.magic = S5_PLUGIN_HDR_MAGIC; bh.abi_major = S5_PLUGIN_ABI_MAJOR;
        bh.entry_off = 1u; bh.payload_size = 32u; bh.bss_size = 32u; bh.crc32 = 0xDEADBEEFu;
        memcpy(bad, &bh, sizeof(bh));
        vsd_put("A:\\MODS\\bad1.s5p", bad, (uint32_t)sizeof(bad));
        vsd_put("A:\\MODS\\LIST.TXT", "bad1.s5p\n", 9u);
    }
    boot_core_subsystems();
    assert(s5_plugin_mgr_load_list() == 0);
    assert(g_plugin_ledger.failed_count == 1u);
    assert(s5_plugin_catalog_move("bad1.s5p", -1) == S5_ERR_INVAL);
    assert(s5_plugin_catalog_move("bad1.s5p", +1) == S5_ERR_INVAL);
    s5_ui_finalize_boot();
    s5_ui_open(S5_UI_PAGE_ROOT);
    s5_ui_get_rail_view(&rv);
    /* Only 全局设置 exists -> 插件管理 row 0 is bad1.s5p showing "失败:CRC错" */
    vcnt = s5_ui_collect_visible_items(s5_ui_get_current_page(), vis, 16u);
    assert(vcnt == 1u);
    s5_ui_format_item_value(vis[0], val_buf, sizeof(val_buf), &is_act);
    assert(strcmp(val_buf, "失败:CRC错") == 0 && is_act == 0);
    /* Toggling failed plugin OFF switches its status cleanly to "已关闭" */
    assert(s5_plugin_catalog_set_enabled("bad1.s5p", 0) == 0);
    s5_ui_refresh_system_pages();
    vcnt = s5_ui_collect_visible_items(s5_ui_get_current_page(), vis, 16u);
    assert(vcnt == 1u);
    s5_ui_format_item_value(vis[0], val_buf, sizeof(val_buf), &is_act);
    assert(strcmp(val_buf, "已关闭") == 0 && is_act == 0);
    s5_ui_close(0);

    /* ---- Test 11: Drive B:\ Dual-Slot Fallback + 0-Plugin Empty Page + Rollback Hidden Slot-0 Reanchor ---- */
    vsd_reset();
    v_drive_a_present = 0;
    put_valid_s5p("B:\\MODS\\mod_b.s5p");
    boot_core_subsystems();
    assert(s5_plugin_mgr_load_list() == 0);
    s5_ui_finalize_boot();
    /* Initially 0 plugins -> 插件管理 shows 1 info item ("当前无可用插件") */
    s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_collect_visible_items(s5_ui_get_current_page(), vis, 16u) == 1u);
    /* Auto-scan falls back from absent A:\MODS to B:\MODS and discovers mod_b.s5p! */
    assert(s5_plugin_catalog_scan_sd() == 1);
    assert(g_plugin_ledger.list_drive == 1u);
    assert(s5_plugin_catalog_set_enabled("mod_b.s5p", 1) == 0);
    assert(s5_plugin_list_save() == S5_OK);
    saved_list = vsd_get_str("B:\\MODS\\LIST.TXT");
    assert(saved_list && strstr(saved_list, "\nmod_b.s5p\n") != NULL);

    /* Verify P1-5: rolling back last item on S5_UI_PAGE_ROOT re-anchors off hidden slot 0! */
    s5_ui_set_loading_owner(5);
    static const S5UiItemSpec root_it = {
        .plugin_fourcc = 0x524F4F54u, .item_id = 99u, .kind = S5_UI_INFO, .label = "RootOnly",
    };
    assert(s5_ui_register_item(S5_UI_PAGE_ROOT, &root_it) >= 0);
    s5_ui_set_loading_owner(-1);
    s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_get_current_page() == S5_UI_PAGE_ROOT);
    s5_ui_rollback_owner(5);
    assert(s5_ui_get_current_page() != S5_UI_PAGE_ROOT); /* Re-anchored cleanly to 全局设置! */
    s5_ui_close(0);

    /* ---- Test 12: One-Shot RAM s5_plugin_hot_run() & FLAG_HOTRUN Mutual Exclusion ---- */
    {
        uint8_t hr_buf[sizeof(S5PluginHeader) + 36u];
        uint8_t norm_buf[sizeof(S5PluginHeader) + 36u];
        uint32_t hr_len   = build_s5p_buf(hr_buf, S5_PLG_HDR_FLAG_HOTRUN, 4u, 1);
        uint32_t norm_len = build_s5p_buf(norm_buf, 0u, 0u, 0);
        uint32_t arena_before = s5_plugin_arena_free_bytes();
        uint8_t  listed_before = g_plugin_ledger.listed_count;
        char     out_buf[128];
        int32_t  out_rc = 0;

        /* Mutual exclusion: hot_load rejects FLAG_HOTRUN, hot_run rejects normal & unknown flags */
        assert(s5_plugin_hot_load("hr_bad.s5p", hr_buf, hr_len, 0, 0, 0) == (int)S5_PLG_ERR_HDR);
        assert(s5_plugin_hot_run(norm_buf, norm_len, "", out_buf, sizeof(out_buf), &out_rc) == (int)S5_PLG_ERR_HDR);
        uint32_t bad_flag_len = build_s5p_buf(norm_buf, 3u, 0u, 0);
        assert(s5_plugin_hot_run(norm_buf, bad_flag_len, "", out_buf, sizeof(out_buf), &out_rc) == (int)S5_PLG_ERR_HDR);

        /* Bad CRC32 & OOB reloc rejected */
        hr_buf[sizeof(S5PluginHeader)] ^= 0xFFu;
        assert(s5_plugin_hot_run(hr_buf, hr_len, "", out_buf, sizeof(out_buf), &out_rc) == (int)S5_PLG_ERR_CRC);
        hr_buf[sizeof(S5PluginHeader)] ^= 0xFFu;
        uint32_t bad_rel_len = build_s5p_buf(norm_buf, S5_PLG_HDR_FLAG_HOTRUN, 32u, 1);
        assert(s5_plugin_hot_run(norm_buf, bad_rel_len, "", out_buf, sizeof(out_buf), &out_rc) == (int)S5_PLG_ERR_RELOC);

        /* Valid one-shot execution: captures output + return code, 0 ledger mutation, 0 arena leak */
        s5_plugin_host_set_hotrun_resolver(mock_hotrun_fn);
        assert(s5_plugin_hot_run(hr_buf, hr_len, "probe42", out_buf, sizeof(out_buf), &out_rc) == (int)S5_PLG_OK);
        assert(out_rc == 42);
        assert(strcmp(out_buf, "arg=probe42 n=12345 h=0xCAFEBABE") == 0);
        assert(s5_plugin_arena_free_bytes() == arena_before);
        assert(g_plugin_ledger.listed_count == listed_before);
        assert(s5_plugin_get_ledger() == &g_plugin_ledger);
        s5_plugin_host_set_hotrun_resolver(0);
    }

    /* Clean shutdown */
    s5_plugin_deinit_all(S5_DEINIT_UNLOAD);
    s5_hook_remove_all();
    s5_ui_shutdown();
    s5_kv_shutdown();
    s5_heap_shutdown();

    printf("[PASS] Tier 1 Plugin Manager E2E: LIST.TXT + Canonical Sort + KV Retention + Auto-Scan + Toggle/Reorder + No-SD Retry/Flush + 24/32 Caps + Drive-B Fallback + Hidden-Root Reanchor + HotRun\n");
    return 0;
}
