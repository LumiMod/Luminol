/* Tier 1 Host-Native Unit Tests:
 *   1. Tail-Appended Chained Dynamic Hook Engine (Thumb16/32 Classifier, Chaining, Conflict, Firewall)
 *   2. Dynamic UI Framework (Registration, LIST.TXT order, Rollback, 3-level Nav, Pagination,
 *      L1/L2/L3 Dynamic Refresh + Dirty-Diff Suppression, TLV Config Save/Load & CRC Reject)
 */
#define S5_HOST_TEST 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "s5_sdk.h"
#include "s5_auth.h"
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"
#include "s5_wifi_ui.h"
#include "s5_devlink.h"
#include "s5_sched_abi.h"
#include "s5_ble_bus_abi.h"
#include "common/s5_galios_svc.h"
#include "common/s5_ble_gatt.h"
#include "../plugins/geotag_inc/s5_geo_core.h"
#include "common/s5_photo_cdu.h"
#include "common/s5_lv_lut.h"
#include "common/s5_smp_pool.h"
#include "common/s5_gl_lookup.h"
#include "../plugins/lumixlab_inc/s5_lab_ble_codec.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../plugins/lumixlab_inc/s5_lab_http.h"
#pragma GCC diagnostic pop
#include "../plugins/burst_inc/s5_burst_logic.h"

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
volatile uint8_t  s5_var_osd_lang_id_mock = 6u;
volatile uint32_t s5_var_osd_ready_flag_mock = 1u;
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

static const char *v_fail_open_path_a = 0;
static const char *v_fail_open_path_b = 0;
static const char *v_fail_open_path_c = 0;
static int         v_block_temp_write = 0;

uint32_t s5_fw_fs_parse_path(const char *p, uint32_t *d, const char **r, uint16_t *f) { *d = 1u; *r = p; *f = 0u; return 0u; }
uint32_t s5_fw_fs_open(uint32_t d, uint32_t *fd, const char *r, uint32_t m) {
    (void)d; assert(m != 0x0401u);
    if (!v_sd_present) return 0xA406u;
    if (m != S5_FS_MODE_READ) {
        if ((v_fail_open_path_a && strcmp(r, v_fail_open_path_a) == 0) ||
            (v_fail_open_path_b && strcmp(r, v_fail_open_path_b) == 0) ||
            (v_fail_open_path_c && strcmp(r, v_fail_open_path_c) == 0) ||
            (v_block_temp_write && strcmp(r, "A:\\S5_UD_T.BIN") == 0))
            return 0xA406u;
    }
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
    assert(plen >= 6u && plen <= 63u && strcmp(sp->pattern + plen - 3u, "*.*") == 0);
    size_t pfx_len = plen - 3u; /* e.g. "A:\\" or "A:\\MODS\\" */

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
int32_t s5_fw_fs_file_exists(const char *path) {
    if (!v_sd_present || !path) return 0;
    for (uint32_t i = 0u; i < VSD_MAX_FILES; ++i) {
        if (v_files[i].used && strcmp(v_files[i].path, path) == 0) return 1;
    }
    return 0;
}
int32_t s5_fw_fs_unlink(const char *path) {
    if (!v_sd_present || !path) return -1;
    for (uint32_t i = 0u; i < VSD_MAX_FILES; ++i) {
        if (v_files[i].used && strcmp(v_files[i].path, path) == 0) {
            v_files[i].used = 0;
            v_files[i].len = 0u;
            return 0;
        }
    }
    return -1;
}
int32_t s5_fw_fs_dir_exists(const char *path) {
    if (!v_sd_present || !path) return 0;
    size_t n = strlen(path);
    if (n < 3u) return 0;
    char pfx[68];
    if (n >= sizeof(pfx) - 2u) return 0;
    memcpy(pfx, path, n);
    if (pfx[n - 1u] != '\\') pfx[n++] = '\\';
    pfx[n] = '\0';
    for (uint32_t i = 0u; i < VSD_MAX_FILES; ++i) {
        if (v_files[i].used && strncmp(v_files[i].path, pfx, n) == 0) return 1;
    }
    return 0;
}
uint32_t s5_fw_fs_fstat_raw(uint32_t fd, void *stat_buf_576) {
    if (!stat_buf_576 || v_open_slot < 0 || v_open_slot >= (int)VSD_MAX_FILES || !v_files[v_open_slot].used)
        return 0xA406u;
    (void)fd;
    memset(stat_buf_576, 0, 0x240u);
    uint64_t sz = (uint64_t)v_files[v_open_slot].len;
    uint32_t lo = (uint32_t)(sz & 0xFFFFFFFFu);
    uint32_t hi = (uint32_t)(sz >> 32);
    memcpy((uint8_t *)stat_buf_576 + 0x208u, &lo, 4u);
    memcpy((uint8_t *)stat_buf_576 + 0x20Cu, &hi, 4u);
    return 0u;
}
static int32_t v_twai_sem_rc = 0;
int32_t s5_fw_rtos_twai_sem(uint32_t sem_id, int32_t timeout_ticks) {
    (void)sem_id; (void)timeout_ticks;
    return v_twai_sem_rc;
}
uint32_t s5_fw_egl_query_surface(uint32_t d, uint32_t s, uint32_t a, int32_t *v) { (void)d; (void)s; *v = (a == 0x3057u) ? 960 : 640; return 1u; }
void     s5_fw_vg_seti(uint32_t p, int32_t v) { (void)p; (void)v; }
int32_t  s5_fw_vg_geti(uint32_t p) { (void)p; return 1; }
void     s5_fw_vg_setfv(uint32_t p, int32_t c, const uint32_t *v) { (void)p; (void)c; (void)v; }
void     s5_fw_vg_getfv(uint32_t p, int32_t c, uint32_t *v) { (void)p; if (v) for (int32_t i = 0; i < c; ++i) v[i] = 0u; }
void     s5_fw_vg_clear(int32_t x, int32_t y, int32_t w, int32_t h) { (void)x; (void)y; (void)w; (void)h; }
void     s5_fw_commit_ui(void) { v_commit_calls++; }
void     s5_fw_key_dispatch(uint32_t *ev) { (void)ev; }
static int v_phys_key_gate_ret = 0;
int      s5_fw_phys_key_gate(void) { return v_phys_key_gate_ret; }

/* Mock Eco/Sleep/Standby firmware globals & hooks */
volatile uint8_t  s5_var_eco_state_mock[4] = { 1u, 1u, 1u, 0u };
volatile uint32_t s5_var_poff_reason_mock  = 0u;
volatile uint32_t s5_var_phys_pwr_sw_mock  = 1u;
volatile uint16_t s5_var_disp_mon_mask_mock = 0u;
volatile uint8_t  s5_var_lv_standby_mock    = 0u;

static uint32_t v_eco_can_sleep_ret   = 9u;
static uint32_t v_eco_busy_ret        = 0u;
static uint32_t v_eco_timer_stop_cnt  = 0u;
static uint32_t v_eco_timer_stop_last = 0u;
static uint32_t v_eco_timer_rst_cnt   = 0u;
static uint32_t v_eco_5min_rst_cnt    = 0u;
static uint32_t v_disp_mon_off_cnt    = 0u;
static uint32_t v_disp_mon_off_last_e = 0u;
static uint32_t v_disp_mon_off_last_m = 0u;
static uint32_t v_lv_standby_cnt      = 0u;
static uint32_t v_lv_standby_exit_cnt = 0u;
static uint32_t v_lv_standby_skip     = 0u;
static uint32_t v_eco_ps_lvf_cnt      = 0u;
static uint32_t v_eco_key_sleep_cnt   = 0u;
static uint32_t v_eye_sensor_calls    = 0u;
static uint8_t  v_eye_sensor_seen_b32 = 0u;

static void mock_eye_sensor_fn(void *pkt) {
    v_eye_sensor_calls++;
    v_eye_sensor_seen_b32 = pkt ? ((const uint8_t *)pkt)[0x32] : 0u;
}

void     s5_fw_eco_timer_reset(void) {
    v_eco_timer_rst_cnt++;
    /* Mirrors real 0x06844DD4: always calls lv_standby_exit() (clears 0x08AA68DC),
     * and only clears disp_mon_mask bit 1 when eco_is_mon_off() != 0. */
    s5_var_lv_standby_mock = 0u;
    if (s5_fw_eco_is_mon_off() != 0u)
        s5_var_disp_mon_mask_mock &= (uint16_t)~2u;
    if (s5_var_eco_state_mock[0] == 2u)
        s5_var_eco_state_mock[0] = 0u;
}
void     s5_fw_eco_5min_reset(void) { v_eco_5min_rst_cnt++; }
uint32_t s5_fw_eco_can_sleep(uint32_t mode, uint32_t flag) { (void)mode; (void)flag; return v_eco_can_sleep_ret; }
void     s5_fw_eco_fsm_step(void) {}
void     s5_fw_eco_ps_lvf_sleep(void) { v_eco_ps_lvf_cnt++; s5_var_eco_state_mock[0] = 5u; }
uint32_t s5_fw_eco_is_mon_off(void) {
    return (s5_var_eco_state_mock[0] == 2u && s5_var_eco_state_mock[1] != 0u) ? 1u : 0u;
}
void     s5_fw_eco_key_sleep_req(void) { v_eco_key_sleep_cnt++; s5_var_eco_state_mock[0] = 4u; }
void     s5_fw_eco_timer_stop(uint32_t timer_id) { v_eco_timer_stop_cnt++; v_eco_timer_stop_last = timer_id; }
uint32_t s5_fw_eco_busy_check(void) { return v_eco_busy_ret; }
void     s5_fw_disp_sleep_suppress(uint32_t enable, uint32_t mask) { (void)enable; (void)mask; }
void     s5_fw_disp_mon_off_set(uint32_t enable, uint32_t mask) {
    v_disp_mon_off_cnt++; v_disp_mon_off_last_e = enable; v_disp_mon_off_last_m = mask;
    if (enable) s5_var_disp_mon_mask_mock |= (uint16_t)mask;
    else        s5_var_disp_mon_mask_mock &= (uint16_t)~mask;
}
void     s5_fw_lv_standby_enter(void) {
    v_lv_standby_cnt++;
    if (!v_lv_standby_skip)
        s5_var_lv_standby_mock = 1u;
}
void     s5_fw_lv_standby_exit(void) {
    v_lv_standby_exit_cnt++;
    s5_var_lv_standby_mock = 0u;
}
void     s5_fw_poff_request(uint32_t reason_mask) { s5_var_poff_reason_mock |= reason_mask; }
int      s5_fw_lv_style_gate(uint32_t s) { return s == 0x0Bu; }
int32_t  s5_fw_rtos_dly_tsk(uint32_t ms) { (void)ms; return 0; }
static void host_sha256(const void *data, uint32_t len, uint8_t out32[32]) {
    static const uint32_t K[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t h[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    uint32_t total = (uint32_t)((len + 9u + 63u) & ~63u);
    uint8_t *msg = (uint8_t *)calloc(1u, total);
    if (!msg) return;
    if (len > 0u && data) memcpy(msg, data, len);
    msg[len] = 0x80u;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; ++i) msg[total - 1u - (uint32_t)i] = (uint8_t)(bits >> (i * 8));
    for (uint32_t off = 0u; off < total; off += 64u) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            const uint8_t *p = msg + off + (uint32_t)i * 4u;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t x = w[i - 15], y = w[i - 2];
            uint32_t s0 = ((x >> 7) | (x << 25)) ^ ((x >> 18) | (x << 14)) ^ (x >> 3);
            uint32_t s1 = ((y >> 17) | (y << 15)) ^ ((y >> 19) | (y << 13)) ^ (y >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a=h[0], b=h[1], c=h[2], d=h[3], e=h[4], f=h[5], g=h[6], hh=h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = ((e >> 6) | (e << 26)) ^ ((e >> 11) | (e << 21)) ^ ((e >> 25) | (e << 7));
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = ((a >> 2) | (a << 30)) ^ ((a >> 13) | (a << 19)) ^ ((a >> 22) | (a << 10));
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    free(msg);
    for (int i = 0; i < 8; ++i) {
        out32[i*4+0] = (uint8_t)(h[i] >> 24);
        out32[i*4+1] = (uint8_t)(h[i] >> 16);
        out32[i*4+2] = (uint8_t)(h[i] >> 8);
        out32[i*4+3] = (uint8_t)(h[i]);
    }
}
void     s5_fw_sha256(const void *d, uint32_t l, uint8_t *o) { host_sha256(d, l, o); }
void     s5_fw_hw_reboot(void) {}
static uint32_t v_icc_kicks = 0u;
static uint32_t v_icc_last_op = 0u;
static uint32_t v_c3_kicks = 0u;
static S5Cpu3BootMsg v_c3_last_msg;
int32_t  s5_fw_icc_write(uint16_t ch, const void *buf, uint32_t len, int32_t timeout) {
    (void)timeout;
    if (ch == S5_C3_ICC_CH) {
        assert(len == sizeof(S5Cpu3BootMsg));
        memcpy(&v_c3_last_msg, buf, sizeof(v_c3_last_msg));
        v_c3_kicks++;
        return (int32_t)len;
    }
    assert(ch == S5_NET_ICC_CH_LINUX);
    if (len >= sizeof(S5NetIccDoorbell)) {
        S5NetIccDoorbell db;
        memcpy(&db, buf, sizeof(db));
        v_icc_last_op = db.op;
    }
    v_icc_kicks++;
    return (int32_t)len;
}
int32_t  s5_fw_icc_reg_cb(uint16_t ch, void *cb) { (void)ch; (void)cb; return 0; }
void     s5_ui_render_overlay(uint32_t dpy, uint32_t surf) { (void)dpy; (void)surf; }
int      s5_ui_render_check_truncated(uint8_t focus_zone, int has_l2, int show_chevron,
                                      const char *label, const char *value,
                                      int *out_lbl_trunc, int *out_val_trunc) {
    (void)focus_zone; (void)has_l2; (void)show_chevron;
    const char *lp = label ? label : "";
    const char *vp = value ? value : "";
    int lt = (strlen(lp) > 24u) ? 1 : 0;
    int vt = (strlen(vp) > 24u) ? 1 : 0;
    if (out_lbl_trunc) *out_lbl_trunc = lt;
    if (out_val_trunc) *out_val_trunc = vt;
    return (lt || vt) ? 1 : 0;
}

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
    assert(s5_hook_test_thumb32_safe(0xED9Fu, 0x0A00u) == 0); /* VLDR [PC] */
    assert(s5_hook_test_thumb32_safe(0xF99Fu, 0x0010u) == 0); /* LDRSB.W [PC] */
    assert(s5_hook_test_thumb32_safe(0xF9BFu, 0x0010u) == 0); /* LDRSH.W [PC] */
    assert(s5_hook_test_thumb32_safe(0xF85Du, 0xFB04u) == 0); /* LDR.W pc, [sp], #4 */
    assert(s5_hook_test_thumb32_safe(0xEB0Fu, 0x0001u) == 0); /* ADD.W r0, pc, r1 */
    assert(s5_hook_test_thumb32_safe(0xEA0Fu, 0x0001u) == 0); /* AND.W r0, pc, r1 */
    assert(s5_hook_test_thumb32_safe(0xEA4Fu, 0x0001u) == 1); /* MOV.W r0, r1 (Rn=15 unused) */
    assert(s5_hook_test_thumb32_safe(0xEA6Fu, 0x0001u) == 1); /* MVN.W r0, r1 (Rn=15 unused) */

    /* Redline firewall bit-31 normalization, u32 wraparound, MMIO/usbcharge/gate & cross-domain checks */
    assert(s5_addr_is_protected(0x862A0000u, 4u) == 1);
    assert(s5_addr_is_protected(0x00000000u, 4u) == 1);
    assert(s5_addr_is_protected(0x06270000u, 4u) == 1);
    assert(s5_addr_is_protected(0x066BFE9Au, 4u) == 1);
    assert(s5_addr_is_protected(0x07FE7000u, 4u) == 1);
    assert(s5_addr_is_protected(0x8F000000u, 4u) == 1);
    assert(s5_addr_is_protected(0xFFFFFFFCu, 8u) == 1);
    /* Hardware MMIO (NAND, UART2 usbcharge, PMIC SPI3, SDHCI, dram_sleep SRAM) & firmware gaps */
    assert(s5_addr_is_protected(0x40000000u, 4u) == 1);
    assert(s5_addr_is_protected(0x70021000u, 4u) == 1); /* NAND controller */
    assert(s5_addr_is_protected(0x70028000u, 4u) == 1); /* dram_sleep SRAM */
    assert(s5_addr_is_protected(0x7C300000u, 4u) == 1); /* SDHCI */
    assert(s5_addr_is_protected(0x7F043000u, 4u) == 1); /* PMIC SPI3 */
    assert(s5_addr_is_protected(0x7F052000u, 4u) == 1); /* UART2 usbcharge */
    assert(s5_addr_is_protected(0x7FFFFFFCu, 8u) == 1); /* Cross-0x80000000 low-vector alias */
    assert(s5_addr_is_protected(0xC0000000u, 4u) == 1); /* Kernel/high VA fail-closed */
    assert(s5_addr_is_protected(0x0686740Eu, 8u) == 1); /* usbcharge Phase-D trigger */
    assert(s5_addr_is_protected(0x06448EA6u, 4u) == 1); /* UART2 usbcharge burn engine */
    assert(s5_addr_is_protected(0x0644FC2Au, 4u) == 1); /* Hard PMIC power-off */
    assert(s5_addr_is_protected(0x068C704Eu, 4u) == 1); /* ECDSA switch gap */
    assert(s5_addr_is_protected(0x068C7274u, 4u) == 1); /* Safe-Updater gate branch */
    assert(s5_addr_is_protected(0x066C0038u, 4u) == 0);
    assert(s5_addr_is_protected(0x06475632u, 4u) == 0);
    assert(s5_addr_is_protected(0x877537A2u, 4u) == 0); /* Valid High-VA postboot3 hook */

    s5_hook_init();
    S5HookId id_a = -1, id_b = -1, id_c = -1, id_bad = -1;
    void *dummy_slot = 0;
    assert(s5_hook_inline(0x063C8BE2u, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_PROTECTED);
    assert(s5_hook_inline(0x070F8000u, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_PROTECTED);
    assert(s5_hook_inline(0x070FA000u, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_PROTECTED);

    s_next_a = fn_stock;
    assert(s5_hook_inline(0x064C3CDAu, (void *)fn_a, &id_a, (void **)&s_next_a) == S5_HOOK_OK);
    /* Bank-0 High-VA alias (0x864C3CDA) must chain onto the SAME site (1 site, 2 nodes), never clobber! */
    assert(s5_hook_inline(0x864C3CDAu, (void *)fn_b, &id_b, (void **)&s_next_b) == S5_HOOK_OK);
    assert(s5_hook_inline(0x064C3CDAu, (void *)fn_c, &id_c, (void **)&s_next_c) == S5_HOOK_OK);
    assert(s5_hook_site_count() == 1u && s5_hook_active_count() == 3u);
    assert(s5_hook_bl(0x064C3CDAu, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_inline(0x064C3CDCu, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_inline(0x864C3CDCu, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_CONFLICT);

    /* Duplicate replacement OR shared next_fn_slot on the same site must return CONFLICT
     * (prevents self-referential next_fn_slot infinite recursion under concurrent poll_heal) */
    assert(s5_hook_inline(0x064C3CDAu, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_inline(0x864C3CDAu, (void *)fn_b, &id_bad, &dummy_slot) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_inline(0x064C3CDAu, (void *)fn_stock, &id_bad, (void **)&s_next_a) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_inline(0x064C3CDAu, (void *)fn_c, &id_bad, (void **)&s_next_c) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_site_count() == 1u && s5_hook_active_count() == 3u);

    trace_reset(); assert(fn_a(0) == 107); assert(strcmp(g_trace, "ABC*") == 0);
    assert(s5_hook_remove(id_b) == S5_HOOK_OK);
    trace_reset(); assert(fn_a(0) == 105); assert(strcmp(g_trace, "AC*") == 0);
    assert(s5_hook_remove(id_a) == S5_HOOK_OK);
    trace_reset(); assert(fn_c(0) == 104); assert(strcmp(g_trace, "C*") == 0);
    assert(s5_hook_remove(id_c) == S5_HOOK_OK);
    assert(s5_hook_site_count() == 0u && s5_hook_active_count() == 0u);

    /* Same-site duplicate guard on BL hooks (reproduces DevLink concurrent poll_heal race) */
    s_next_a = fn_stock;
    assert(s5_hook_bl(0x064C3CE0u, (void *)fn_a, &id_a, (void **)&s_next_a) == S5_HOOK_OK);
    assert(s5_hook_bl(0x064C3CE0u, (void *)fn_a, &id_bad, (void **)&s_next_a) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_bl(0x064C3CE0u, (void *)fn_a, &id_bad, &dummy_slot) == S5_HOOK_ERR_CONFLICT);
    assert(s5_hook_bl(0x064C3CE0u, (void *)fn_b, &id_bad, (void **)&s_next_a) == S5_HOOK_ERR_CONFLICT);
    assert(s_next_a == fn_stock && s5_hook_site_count() == 1u && s5_hook_active_count() == 1u);
    trace_reset(); assert(fn_a(0) == 101); assert(strcmp(g_trace, "A*") == 0);
    assert(s5_hook_remove(id_a) == S5_HOOK_OK);
    /* Re-attaching the same replacement/slot after clean removal must succeed */
    s_next_a = fn_stock;
    assert(s5_hook_bl(0x064C3CE0u, (void *)fn_a, &id_a, (void **)&s_next_a) == S5_HOOK_OK);
    assert(s5_hook_remove(id_a) == S5_HOOK_OK);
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
    assert(strcmp(s5_ui_get_page_title(S5_UI_PAGE_ROOT), "插件功能") == 0);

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
        .label = "ToggleA", .ctx = &m_toggle, .get_val = t_get_i32, .set_val = t_set_i32
    };
    S5UiItemSpec it_enum = {
        .plugin_fourcc = 0x48504C41u, .item_id = 2u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST, .label = "EnumA",
        .enum_labels = M_ENUM_LBLS, .enum_count = 3u,
        .ctx = &m_enum, .get_val = t_get_i32, .set_val = t_set_i32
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

    s5_ui_finalize_boot(); /* Slot 0 has 8 items; built-in "全局设置" is its own L1 tab with L2 "插件管理"+"配置管理" */
    assert(s5_ui_collect_visible_items(S5_UI_PAGE_ROOT, 0, S5_UI_MAX_ITEMS) == 8u);

    /* 2. Dynamic is_visible() hiding & runtime unregister */
    m_vis = 0;
    assert(s5_ui_collect_visible_items(S5_UI_PAGE_ROOT, 0, S5_UI_MAX_ITEMS) == 7u);
    m_vis = 1;
    assert(s5_ui_collect_visible_items(S5_UI_PAGE_ROOT, 0, S5_UI_MAX_ITEMS) == 8u);

    /* 3. Open UI, mutate items, push/pop subpage, scroll past 7-row window */
    s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_is_open() == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* ToggleA: 0 -> 1 */
    assert(m_toggle == 1 && g_ui_state.cfg_status == S5_UI_CFG_DIRTY);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* Pure hierarchy key: MUST NOT mutate EnumA! */
    assert(m_enum == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DIAL_R) == 1); /* Dial CW adjusts EnumA: 0 -> 1 */
    assert(m_enum == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* RIGHT enters SubA subpage! */
    assert(g_ui_state.nav_depth == 2u && s5_ui_get_current_page() == sub_pg);
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* LEFT exits SubA back to Root! */
    assert(g_ui_state.nav_depth == 1u && s5_ui_get_current_page() == S5_UI_PAGE_ROOT);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* Push SubA again via SET */
    assert(g_ui_state.nav_depth == 2u && s5_ui_get_current_page() == sub_pg);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* IntSub fast_step: 20 -> 40 */
    assert(m_int == 40);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* ActSub */
    assert(m_act == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_Q_MENU) == 1); /* Pop back to Root */
    assert(g_ui_state.nav_depth == 1u && s5_ui_get_current_page() == S5_UI_PAGE_ROOT);

    /* Scroll down to item 7 (index 7 -> scroll_top MUST advance to 1 with 7 rows/page!) */
    for (int k = 0; k < 5; ++k) assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    uint32_t cur = 0u, stop = 0u, dep = 0u;
    s5_ui_get_nav_view(&cur, &stop, 0, &dep);
    assert(cur == 7u && stop == 1u && dep == 1u);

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

    /* 3c. Left Vertical Rails: LIST -> LEFT (L1) -> DOWN ("全局设置") -> RIGHT (L2 "插件管理") -> RIGHT (LIST) -> DISP (Detail Dialog) + DIAL reorder */
    S5UiRailView rv;
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* LIST -> L1 ("插件功能", no L2) */
    s5_ui_get_rail_view(&rv);
    assert(rv.focus_zone == S5_UI_FOCUS_L1 && rv.l1_count == 3u && rv.has_l2 == 0u);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L1 -> "全局设置" (has L2!) */
    s5_ui_get_rail_view(&rv);
    assert(rv.l1_sel == 1u && rv.has_l2 == 1u && rv.l2_count == 3u);
    assert(strcmp(s5_ui_get_page_title(rv.active_l1), "全局设置") == 0);
    assert(strcmp(s5_ui_get_page_title(rv.active_l2), "插件管理") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L1 -> L2 */
    s5_ui_get_rail_view(&rv);
    assert(rv.focus_zone == S5_UI_FOCUS_L2);
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L2 -> LIST (2 plugins!) */
    assert(s5_ui_collect_visible_items(s5_ui_get_current_page(), 0, S5_UI_MAX_ITEMS) == 2u);
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);  /* DISP opens lut17.s5p detail modal dialog */
    assert(s5_ui_is_dialog_open() == 1);
    assert(strcmp(s5_ui_get_active_dialog()->title, "lut17.s5p") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* dismiss detail dialog */
    assert(s5_ui_is_dialog_open() == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* LIST -> L2 */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L2 -> "配置管理" (5 items incl. 调试日志 & 界面语言) */
    assert(s5_ui_collect_visible_items(s5_ui_get_current_page(), 0, S5_UI_MAX_ITEMS) == 5u);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L2 -> "按键映射" */
    s5_ui_get_rail_view(&rv);
    assert(rv.l2_count == 3u && rv.l2_sel == 2u);
    assert(strcmp(s5_ui_get_page_title(rv.active_l2), "按键映射") == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);    /* L2 -> "配置管理" */
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* L2 -> L1 */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);    /* L1 -> "插件功能" */
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L1 -> LIST (cursor=0, LiveCounter index 3 is visible!) */

    /* 3d. DISP full-text viewer (replaces global reset shortcut; only pops modal on truncated text!) */
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(s5_ui_is_dialog_open() == 0); /* Short item -> toast only, NO accidental reset dialog! */
    S5UiItemSpec long_it = {
        .plugin_fourcc = 0x54535431u, .item_id = 99u, .kind = S5_UI_INFO,
        .label = "VeryLongPluginLabelThatExceedsColumnWidth",
    };
    S5UiHandle long_h = s5_ui_register_item(s5_ui_get_current_page(), &long_it);
    assert(long_h >= 0);
    /* Jump to newly appended long_it (UP wraps from 0 -> last item) */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(s5_ui_is_dialog_open() == 1);
    assert(s5_ui_get_active_dialog()->btn_count == 1u);
    assert(strstr(s5_ui_get_active_dialog()->message, "VeryLongPluginLabelThatExceedsColumnWidth") != NULL);
    /* Pressing DISP again dismisses the single-button full-text dialog cleanly */
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(s5_ui_is_dialog_open() == 0);
    assert(s5_ui_unregister_item(long_h) == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1); /* wrap back to cursor=0 */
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
    s5_sched_init();
    assert(s5_ui_cfg_save() == 5); /* ToggleA, EnumA, IntSub, Global Debug Log (0xF005), UI Language (0xF001) */
    {
        /* P2-1 regression: s5_ui_cfg_save() MUST NOT leave zombie s5_sched jobs! */
        S5SchedStats sst_save;
        s5_sched_get_stats(&sst_save);
        assert(sst_save.pending_jobs == 0u && s5_kv_is_async_pending() == 0);

        /* P2-1 regression: s5_ui_close(1) expedites dirty RAM KV with 1 urgent job (0 zombie jobs) */
        S5KvHandle h_sys_ui = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
        assert(h_sys_ui != S5_KV_INVALID_HANDLE);
        s5_ui_open(S5_UI_PAGE_ROOT);
        s5_kv_auto_flush_pause();
        assert(s5_kv_set_i32(h_sys_ui, "_ui.102", 45) == S5_KV_OK);
        s5_kv_auto_flush_resume();
        assert(g_kv_state.dirty == 1u && s5_kv_is_async_pending() == 0);
        s5_ui_close(1);
        s5_sched_get_stats(&sst_save);
        assert(sst_save.pending_jobs == 1u && s5_kv_is_async_pending() == 1);
        s5_sched_tick(10u);
        assert(s5_kv_is_async_pending() == 0 && g_kv_state.dirty == 0u && g_ui_state.cfg_status == S5_UI_CFG_SAVED);

        /* P1-2 regression: s5_kv_block_async() before s5_ui_flush_pre_poweroff() posts 0 jobs & drains KV */
        assert(s5_kv_set_i32(h_sys_ui, "_ui.102", 40) == S5_KV_OK);
        s5_sched_init();
        s5_kv_block_async();
        s5_ui_flush_pre_poweroff();
        s5_sched_get_stats(&sst_save);
        assert(sst_save.pending_jobs == 0u && s5_kv_is_async_pending() == 0);
        assert(s5_kv_flush_pre_poweroff() == S5_KV_OK && g_kv_state.dirty == 0u);
        g_ui_state.cfg_status = S5_UI_CFG_SAVED;
    }
    int slot_a = vsd_find("A:\\S5_UD_A.BIN");
    assert(g_ui_state.cfg_status == S5_UI_CFG_SAVED && slot_a >= 0 && v_files[slot_a].len > 36u);
    m_toggle = 0; m_enum = 0; m_int = 0;
    s5_kv_init(0u);
    assert(s5_ui_cfg_load() == 5);
    assert(m_toggle == 1 && m_enum == 1 && m_int == 40 && g_ui_state.cfg_status == S5_UI_CFG_LOADED);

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

    /* Diagnostic event ring capture & wrap-around (suppressed when OFF, active when ON) */
    g_ui_diag.evt_count = 0u;
    g_ui_diag.evt_head  = 0u;
    g_ui_diag.need_flush = 0u;
    s5_log_set_enabled(0);
    s5_ui_diag_event("VGER", 0x00041000u, 0xCAFE0001u, 0u);
    assert(g_ui_diag.evt_count == 0u && g_ui_diag.need_flush == 0u);

    s5_log_set_enabled(1);
    for (uint32_t i = 0u; i < S5_UI_DIAG_MAX_EVTS + 5u; ++i)
        s5_ui_diag_event("VGER", 0x00041000u + i, 0xCAFE0001u, i);
    assert(g_ui_diag.evt_count == S5_UI_DIAG_MAX_EVTS);
    assert(g_ui_diag.evt_head == 5u);
    assert(g_ui_diag.need_flush == 1u);
    assert(g_ui_diag.events[4].c == S5_UI_DIAG_MAX_EVTS + 4u);
    s5_log_set_enabled(0);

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

static uint32_t s_kv_on_flush_calls = 0u;

static void kv_test_noop_job(void *ctx) {
    if (ctx) (*(uint32_t *)ctx)++;
}

static void kv_test_on_flush(int rc) {
    assert(rc == S5_KV_OK);
    s_kv_on_flush_calls++;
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

    /* Flush #1 -> Single primary S5_UD_A.BIN (gen=1); Mutate & Flush #2 -> staged via S5_UD_T.BIN -> S5_UD_A.BIN (gen=2) */
    assert(s5_kv_flush() == S5_KV_OK && g_kv_state.active_slot == 1u && g_kv_state.generation == 1u);
    assert(vsd_find("A:\\S5_UD_A.BIN") >= 0);
    assert(vsd_find("A:\\S5_UD_T.BIN") < 0);
    assert(vsd_find("A:\\S5_UD_B.BIN") < 0);
    assert(s5_kv_set_i32(ha, "k_i32", 555) == S5_KV_OK);
    assert(s5_kv_flush() == S5_KV_OK && g_kv_state.active_slot == 1u && g_kv_state.generation == 2u);
    assert(vsd_find("A:\\S5_UD_T.BIN") < 0);
    assert(vsd_find("A:\\S5_UD_B.BIN") < 0);

    /* Cold reboot: MUST load single S5_UD_A.BIN (gen=2, k_i32=555) */
    s5_kv_init(0u);
    assert(g_kv_state.generation == 2u && g_kv_state.active_slot == 1u && g_kv_state.load_ok_slots == 1u);
    ha = s5_kv_open_internal("lut17.s5p", 0u);
    int32_t v_i32 = 0; uint32_t v_u32 = 0u; int64_t v_i64 = 0;
    char v_str[32]; uint8_t v_blob[16]; uint32_t blen = 0u;
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == 555);
    assert(s5_kv_get_u32(ha, "k_u32", &v_u32) == S5_KV_OK && v_u32 == 0xCAFEBABEu);
    assert(s5_kv_get_i64(ha, "k_i64", &v_i64) == S5_KV_OK && v_i64 == (int64_t)0x0102030405060708LL);
    assert(s5_kv_get_str(ha, "k_str", v_str, sizeof(v_str), 0) == S5_KV_OK && strcmp(v_str, "short_ok") == 0);
    assert(s5_kv_get_blob(ha, "k_blob", v_blob, sizeof(v_blob), &blen) == S5_KV_OK &&
           blen == sizeof(blob_in) && memcmp(v_blob, blob_in, sizeof(blob_in)) == 0);

    /* Legacy migration & power-loss recovery:
     * Place valid gen=2 copy in S5_UD_B.BIN and corrupt S5_UD_A.BIN -> MUST recover gen=2, rewrite A, unlink B! */
    int idx_a = vsd_find("A:\\S5_UD_A.BIN");
    assert(idx_a >= 0);
    uint8_t saved_good[S5_KV_WIRE_BUF_BYTES];
    uint32_t saved_len = v_files[idx_a].len;
    assert(saved_len <= sizeof(saved_good));
    memcpy(saved_good, v_files[idx_a].data, saved_len);
    assert(s5_file_write_all("A:\\S5_UD_B.BIN", saved_good, saved_len) == S5_OK);
    v_files[idx_a].data[24] ^= 0x80u;
    s5_kv_init(0u);
    assert(g_kv_state.generation == 2u && g_kv_state.active_slot == 1u && g_kv_state.load_ok_slots == 2u);
    assert(vsd_find("A:\\S5_UD_A.BIN") >= 0 && vsd_find("A:\\S5_UD_B.BIN") < 0 && vsd_find("A:\\S5_UD_T.BIN") < 0);
    ha = s5_kv_open_internal("lut17", 0u);
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == 555);

    /* Staging crash-recovery test: corrupt A + intact staging T -> MUST recover T, rewrite A, unlink T! */
    idx_a = vsd_find("A:\\S5_UD_A.BIN");
    assert(idx_a >= 0);
    assert(s5_file_write_all("A:\\S5_UD_T.BIN", saved_good, saved_len) == S5_OK);
    v_files[idx_a].data[24] ^= 0x80u;
    s5_kv_init(0u);
    assert(g_kv_state.generation == 2u && g_kv_state.active_slot == 1u && g_kv_state.load_ok_slots == 4u);
    assert(vsd_find("A:\\S5_UD_A.BIN") >= 0 && vsd_find("A:\\S5_UD_T.BIN") < 0 && vsd_find("A:\\S5_UD_B.BIN") < 0);
    ha = s5_kv_open_internal("lut17", 0u);
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == 555);

    /* Auto-async coalescing on kv_set_* + pre-poweroff drain test (0 manual flush calls!) */
    s5_sched_init();
    s5_kv_set_ready(1u);
    uint32_t fc_before = g_kv_state.flush_count;
    assert(s5_kv_set_i32(ha, "k_i32", 777) == S5_KV_OK && s5_kv_is_async_pending() == 1);
    assert(s5_kv_set_i32(ha, "k_i32", 888) == S5_KV_OK && s5_kv_is_async_pending() == 1);
    assert(s5_kv_set_i32(ha, "k_i32", 888) == S5_KV_OK && s5_kv_is_async_pending() == 1); /* idempotent */
    S5SchedStats sst;
    s5_sched_get_stats(&sst);
    assert(sst.pending_jobs == 1u); /* Coalesced into a SINGLE deferred job! */
    assert(s5_kv_flush_pre_poweroff() == S5_KV_OK);
    assert(g_kv_state.flush_count == fc_before + 1u && g_kv_state.dirty == 0u && s5_kv_is_async_pending() == 0);
    /* Re-init after pre-poweroff block */
    s5_kv_init(0u);
    ha = s5_kv_open_internal("lut17", 0u);
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == 888);

    /* P0-1 regression: Step 2 (S5_UD_A.BIN) write failure MUST protect S5_UD_T.BIN
     * across retries (even if writing T again would fail!). */
    assert(s5_kv_set_i32(ha, "k_i32", 999) == S5_KV_OK);
    v_fail_open_path_a = "A:\\S5_UD_A.BIN";
    v_fail_open_path_b = "B:\\S5_UD_T.BIN";
    v_fail_open_path_c = "B:\\S5_UD_A.BIN";
    assert(s5_kv_flush() == S5_KV_ERR_IO);
    assert(vsd_find("A:\\S5_UD_T.BIN") >= 0); /* Sole intact copy created! */
    /* Retry while BOTH T and A writes fail -> T MUST stay untouched & intact! */
    v_block_temp_write = 1;
    assert(s5_kv_flush() == S5_KV_ERR_IO);
    assert(vsd_find("A:\\S5_UD_T.BIN") >= 0);
    v_fail_open_path_a = 0;
    v_fail_open_path_b = 0;
    v_fail_open_path_c = 0;
    v_block_temp_write = 0;
    /* Next flush commits A using protected T without overwriting T, then cleans T! */
    assert(s5_kv_flush() == S5_KV_OK);
    assert(vsd_find("A:\\S5_UD_A.BIN") >= 0 && vsd_find("A:\\S5_UD_T.BIN") < 0);
    s5_kv_init(0u);
    ha = s5_kv_open_internal("lut17", 0u);
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == 999);

    /* P1-2 regression: delay_ms=0 post failure when sched queue is full MUST roll back pending! */
    assert(s5_kv_set_i32(ha, "k_i32", 1234) == S5_KV_OK); /* s_kv_ready==0 -> staged only */
    s5_sched_init();
    s5_kv_set_ready(1u);
    uint32_t dummy_cnt = 0u;
    for (uint32_t i = 0u; i < S5_SCHED_MAX_JOBS; ++i)
        assert(s5_sched_post_deferred(1000u, S5_SCHED_PRIO_LOW, kv_test_noop_job, &dummy_cnt) == S5_OK);
    assert(s5_kv_flush_async_delay(0u) == S5_KV_ERR_IO);
    assert(s5_kv_is_async_pending() == 0); /* Rolled back, NOT permanently stuck! */
    s5_sched_init();
    assert(s5_kv_flush_async_delay(0u) == S5_KV_OK && s5_kv_is_async_pending() == 1);
    s5_sched_tick(100u);
    assert(s5_kv_is_async_pending() == 0 && g_kv_state.dirty == 0u);

    /* on_flush_cb notification & delay_ms=0 superseding when sched is full */
    s_kv_on_flush_calls = 0u;
    s5_kv_set_flush_cb(kv_test_on_flush);
    assert(g_kv_state.dirty == 0u);
    assert(s5_kv_set_i32(ha, "collected", 42) == S5_KV_OK);
    assert(s5_kv_is_async_pending() == 1);
    uint32_t on_flush_before = s_kv_on_flush_calls;
    assert(s5_kv_flush() == S5_KV_OK && s5_kv_is_async_pending() == 0); /* Sync flush cancels pending & notifies UI! */
    assert(s_kv_on_flush_calls == on_flush_before + 1u);
    s5_sched_init();
    assert(s5_kv_set_i32(ha, "k_i32", 1235) == S5_KV_OK && s5_kv_is_async_pending() == 1);
    for (uint32_t i = 0u; i < S5_SCHED_MAX_JOBS - 1u; ++i)
        assert(s5_sched_post_deferred(1000u, S5_SCHED_PRIO_LOW, kv_test_noop_job, &dummy_cnt) == S5_OK);
    assert(s5_kv_flush_async_delay(0u) == S5_KV_ERR_IO && s5_kv_is_async_pending() == 0);
    s5_sched_init();
    assert(s5_kv_flush_async_delay(0u) == S5_KV_OK && s5_kv_is_async_pending() == 1);
    s5_sched_tick(300u);
    assert(s5_kv_is_async_pending() == 0 && g_kv_state.dirty == 0u);
    /* P2-2 regression: idempotent write of identical value when clean MUST NOT dirty or post async job! */
    assert(g_kv_state.dirty == 0u && s5_kv_is_async_pending() == 0);
    s5_sched_init();
    assert(s5_kv_set_i32(ha, "k_i32", 1235) == S5_KV_OK);
    s5_sched_get_stats(&sst);
    assert(g_kv_state.dirty == 0u && s5_kv_is_async_pending() == 0 && sst.pending_jobs == 0u);
    /* Auto-async on s5_kv_del() */
    assert(s5_kv_del(ha, "collected") == S5_KV_OK && s5_kv_is_async_pending() == 1);
    s5_sched_tick(1000u);
    assert(s5_kv_is_async_pending() == 0 && g_kv_state.dirty == 0u);
    s5_kv_set_flush_cb(0);

    s5_kv_init(0u);
    ha = s5_kv_open_internal("lut17", 0u);
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == 1235);
    assert(s5_kv_get_i32(ha, "collected", &v_i32) == S5_KV_ERR_NOT_FOUND);

    /* ABI v3 check: S5KvSvc stays clean v1 with single manual flush() */
    assert(offsetof(S5KvSvc, flush) + sizeof(((S5KvSvc *)0)->flush) == sizeof(S5KvSvc));

    /* Restore k_i32=888 before Strategy A prune check below */
    assert(s5_kv_set_i32(ha, "k_i32", 888) == S5_KV_OK);
    assert(s5_kv_flush() == S5_KV_OK);

    /* Strategy A Prune: Disable v_patch (only lut17 in LIST.TXT) -> v_patch scrubbed from RAM AND S5_UD_A.BIN (no B/T left)! */
    const char *enabled_only_a[1] = { "lut17.s5p" };
    assert(s5_kv_prune_disabled(enabled_only_a, 1u) == 1);
    assert(g_kv_state.pruned_mods == 1u && g_kv_state.pruned_entries == 2u);

    idx_a = vsd_find("A:\\S5_UD_A.BIN");
    assert(idx_a >= 0 && vsd_find("A:\\S5_UD_B.BIN") < 0 && vsd_find("A:\\S5_UD_T.BIN") < 0);
    assert(!buf_contains_ascii(v_files[idx_a].data, v_files[idx_a].len, "v_patch"));
    assert(!buf_contains_ascii(v_files[idx_a].data, v_files[idx_a].len, "vpatch_only_payload"));

    /* P2-3 regression: shutdown MUST clear g_kv_state.initialized so stale flushes do not wipe disk */
    s5_kv_shutdown();
    assert(g_kv_state.initialized == 0u);
    s5_kv_init(0u);
    assert(g_kv_state.load_ok_slots == 1u && g_kv_state.active_slot == 1u);
    ha   = s5_kv_open_internal("lut17", 0u);
    hb   = s5_kv_open_internal("v_patch", 0u);
    hsys = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    assert(s5_kv_get_i32(ha, "k_i32", &v_i32) == S5_KV_OK && v_i32 == 888);
    assert(s5_kv_get_i32(hsys, "sys_flag", &v_i32) == S5_KV_OK && v_i32 == 7);
    assert(s5_kv_get_i32(hb, "k_i32", &v_i32) == S5_KV_ERR_NOT_FOUND);
    assert(s5_kv_get_str(hb, "secret", v_str, sizeof(v_str), 0) == S5_KV_ERR_NOT_FOUND);
}

static uint8_t s_mock_net_shm[S5_NET_SHM_SIZE];
static int32_t s_net_test_cid = -1;
static char    s_net_test_rx[64];
static uint32_t s_net_test_rx_len = 0u;
static int      s_net_test_closed = 0;
static uint32_t s_udp_test_ip     = 0u;
static uint16_t s_udp_test_port   = 0u;
static uint32_t s_udp_test_ticks  = 0u;
static uint32_t s_udp_test_rx_len = 0u;
static uint8_t  s_udp_test_rx[64];
static const uint8_t *s_udp_test_last_ptr = 0;
static int      s_udp_test_do_retain = 0;
static int32_t  s_udp_test_retained_slot = -1;
static uint32_t s_tcp_phys_done_tok = 0u;
static int32_t  s_tcp_phys_done_res = 0;
static uint32_t s_udp_phys_done_tok = 0u;
static int32_t  s_udp_phys_done_res = 0;

static void net_test_udp_cb(void *ctx, int32_t uid, uint32_t ev,
                            uint32_t ip, uint16_t port, const uint8_t *d, uint32_t len) {
    (void)ctx; (void)uid;
    if (ev == S5_NET_EV_UDP_RECV && len <= sizeof(s_udp_test_rx)) {
        s_udp_test_ip = ip;
        s_udp_test_port = port;
        s_udp_test_last_ptr = d;
        s_udp_test_rx_len = len;
        memcpy(s_udp_test_rx, d, len);
        if (s_udp_test_do_retain) {
            s_udp_test_retained_slot = s5_net_zc_rx_retain(d);
        }
    } else if (ev == S5_NET_EV_TICK) {
        s_udp_test_ticks++;
    } else if (ev == S5_NET_EV_PHYS_DONE && d && len >= sizeof(S5NetSendPhysDone)) {
        const S5NetSendPhysDone *dn = (const S5NetSendPhysDone *)d;
        s_udp_phys_done_tok = dn->token;
        s_udp_phys_done_res = dn->bytes_or_err;
    }
}

static void net_test_accept(void *ctx, int32_t lid, int32_t cid, uint32_t ip, uint16_t port) {
    (void)ctx; (void)lid; (void)ip; (void)port;
    s_net_test_cid = cid;
}
static void net_test_event(void *ctx, int32_t cid, uint32_t ev, const uint8_t *d, uint32_t len) {
    (void)ctx; (void)cid;
    if (ev == S5_NET_EV_DATA && s_net_test_rx_len + len < sizeof(s_net_test_rx)) {
        memcpy(s_net_test_rx + s_net_test_rx_len, d, len);
        s_net_test_rx_len += len;
        s_net_test_rx[s_net_test_rx_len] = '\0';
    } else if (ev == S5_NET_EV_CLOSED) {
        s_net_test_closed = 1;
    } else if (ev == S5_NET_EV_PHYS_DONE && d && len >= sizeof(S5NetSendPhysDone)) {
        const S5NetSendPhysDone *dn = (const S5NetSendPhysDone *)d;
        s_tcp_phys_done_tok = dn->token;
        s_tcp_phys_done_res = dn->bytes_or_err;
    }
}

static uint32_t s_bt_test_st_cnt = 0u, s_bt_test_adv_cnt = 0u, s_bt_test_hci_cnt = 0u;
static char     s_bt_test_name[32];
static void bt_test_cb(void *ctx, uint32_t ev, const void *data, uint32_t len) {
    (void)ctx;
    if (ev == S5_BT_EV_STATUS && len >= sizeof(S5BtStatus)) {
        s_bt_test_st_cnt++;
    } else if (ev == S5_BT_EV_ADV_REPORT && len >= sizeof(S5BtAdvReport)) {
        const S5BtAdvReport *r = (const S5BtAdvReport *)data;
        s_bt_test_adv_cnt++;
        memcpy(s_bt_test_name, r->name, sizeof(s_bt_test_name));
    } else if (ev == S5_BT_EV_HCI_RX && len > 0u) {
        s_bt_test_hci_cnt++;
    }
}

static void test_net_and_stream_fs(void) {
    /* 1. Streaming FAT32 8.3 validation & read/write */
    vsd_reset();
    assert(s5_file_validate_83("A:\\S5_DK.BIN") == S5_OK);
    assert(s5_file_validate_83("B:\\MODS\\NETSSH.S5P") == S5_OK);
    assert(s5_file_validate_83("A:\\TOO_LONG_NAME.BIN") == S5_ERR_INVAL);
    assert(s5_file_validate_83("A:\\BAD.CUBE") == S5_ERR_INVAL);
    assert(s5_file_validate_83("A:\\BAD.DIR\\FILE.TXT") == S5_ERR_INVAL);
    uint32_t fd = 0u;
    assert(s5_file_open("A:\\TEST83.BIN", S5_FOPEN_WRITE, &fd) == S5_OK);
    assert(s5_file_stream_write(fd, "HELLO_NET", 9u) == S5_OK);
    s5_file_stream_close(fd);
    char rbuf[16] = { 0 };
    assert(s5_file_open("A:\\TEST83.BIN", S5_FOPEN_READ, &fd) == S5_OK);
    assert(s5_file_stream_read(fd, rbuf, sizeof(rbuf)) == 9u);
    s5_file_stream_close(fd);
    assert(memcmp(rbuf, "HELLO_NET", 9u) == 0);

    /* 2. s5_net strict zero-overhead disabled check */
    s5_cpu3_host_reset();
    memset(s_mock_net_shm, 0xA5, sizeof(s_mock_net_shm));
    v_icc_kicks = 0u;
    v_c3_kicks = 0u;
    s5_net_host_set_shm(s_mock_net_shm);
    s5_net_init();
    assert(s5_net_is_enabled() == 0);
    assert(s5_net_poll() == 0);
    assert(v_icc_kicks == 0u && v_c3_kicks == 0u);
    assert(s_mock_net_shm[0] == 0xA5u); /* SHM completely untouched when disabled! */
    assert(s5_net_tcp_listen(2222u, net_test_accept, net_test_event, 0) == S5_NET_ERR_DISABLED);
    assert(s5_net_udp_open(2223u, 0u, net_test_udp_cb, 0) == S5_NET_ERR_DISABLED);
    int32_t ztmp = -1;
    assert(s5_net_zc_tx_alloc(&ztmp) == NULL && ztmp == -1);

    /* 2B. Issue #68/#76 regression: cap ICC_ENABLE retries when linux_ready == 0
     *     so a non-NET base NEVER exhausts cpu_iccdrv's 8-slot global icc_localbuf! */
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    assert(v_icc_kicks == 1u && v_icc_last_op == S5_NET_ICC_ENABLE && v_c3_kicks == 0u);
    S5NetShmHdr *hdr = (S5NetShmHdr *)s_mock_net_shm;
    assert(hdr->magic == S5_NET_SHM_MAGIC && hdr->rtos_enabled == 1u && hdr->linux_ready == 0u);
    for (int i = 0; i < 500; ++i) (void)s5_net_poll();
    assert(v_icc_kicks == 3u); /* 1 initial + max 2 retries << 8-slot global icc_localbuf */
    /* Foolproof guard: absent s5netd auto-tripped no_daemon fuse cleanly to 0-overhead OFF */
    assert(s5_net_is_enabled() == 0 && hdr->rtos_enabled == 0u);
    S5NetStatus nd_st;
    assert(s5_net_get_status(&nd_st) == S5_NET_ERR_NO_DAEMON);
    /* Disabling while already auto-disabled must NOT push an orphaned ICC_DISABLE */
    assert(s5_net_set_enabled(0) == S5_NET_OK);
    assert(v_icc_kicks == 3u);
    /* Subsequent enable attempts fast-refuse with 0 ICC kicks until s5ldr is present */
    assert(s5_net_set_enabled(1) == S5_NET_ERR_NO_DAEMON);
    assert(v_icc_kicks == 3u);

    /* 3. Pure SHM ring / TCP / UDP / BT / ZC / SEND_PHYS tests (reset clean state) */
    s5_net_init();
    v_icc_kicks = 0u;
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    assert(v_icc_kicks == 1u && v_icc_last_op == S5_NET_ICC_ENABLE && v_c3_kicks == 0u);
    assert(hdr->magic == S5_NET_SHM_MAGIC && hdr->rtos_enabled == 1u);
    /* Queuing a frame before linux_ready == 1 must not kick ICC; transitioning 0->1 kicks once! */
    int lid = s5_net_tcp_listen_ex(2222u, S5_NET_LISTEN_F_NO_AUTH, net_test_accept, net_test_event, 0);
    assert(lid == 0 && hdr->tx_frames == 1u && v_icc_kicks == 1u);
    hdr->linux_ready = 1u;
    hdr->wifi_up = 1u;
    hdr->ipv4_be = 0x0136A8C0u; /* 192.168.54.1 */
    strcpy(hdr->if_name, "wlan0");
    (void)s5_net_poll();
    assert(v_icc_kicks == 2u && v_icc_last_op == S5_NET_ICC_KICK);

    S5NetStatus st;
    assert(s5_net_get_status(&st) == S5_NET_OK);
    assert(st.enabled == 1u && st.linux_ready == 1u && st.wifi_up == 1u && st.ipv4_be == 0x0136A8C0u);

    /* Inject ACCEPT_EV + RECV_DATA + CONN_CLOSED from simulated Linux into RX ring */
    s_net_test_cid = -1; s_net_test_rx_len = 0u; s_net_test_closed = 0;
    uint8_t *rx = s_mock_net_shm + S5_NET_RX_RING_OFF;
    uint32_t pos = 0u;
    S5NetFrameHdr fh;
    S5NetAcceptEv aev = { 0, 0x0236A8C0u, 54321u, 0u };
    fh.type = S5_NET_MSG_ACCEPT_EV; fh.len = (uint16_t)sizeof(aev); fh.handle = 3;
    memcpy(rx + pos, &fh, sizeof(fh)); pos += sizeof(fh);
    memcpy(rx + pos, &aev, sizeof(aev)); pos += (sizeof(aev) + 3u) & ~3u;

    const char *msg = "SSH-2.0";
    fh.type = S5_NET_MSG_RECV_DATA; fh.len = 7u; fh.handle = 3;
    memcpy(rx + pos, &fh, sizeof(fh)); pos += sizeof(fh);
    memcpy(rx + pos, msg, 7u); pos += (7u + 3u) & ~3u;

    int32_t reason = 0;
    fh.type = S5_NET_MSG_CONN_CLOSED; fh.len = 4u; fh.handle = 3;
    memcpy(rx + pos, &fh, sizeof(fh)); pos += sizeof(fh);
    memcpy(rx + pos, &reason, 4u); pos += 4u;
    hdr->rx_head = pos;

    assert(s5_net_poll() == 3);
    assert(s_net_test_cid == 3 && s_net_test_rx_len == 7u && memcmp(s_net_test_rx, "SSH-2.0", 7u) == 0);
    assert(s_net_test_closed == 1);

    /* 3B. UDP open -> sendto -> simulated Linux UDP_RECV + EV_TICK (KCP timer) -> close */
    s_udp_test_ip = 0u; s_udp_test_port = 0u; s_udp_test_rx_len = 0u; s_udp_test_ticks = 0u;
    int uid = s5_net_udp_open(2223u, S5_NET_UDP_FLAG_REUSEADDR | S5_NET_UDP_FLAG_BROADCAST, net_test_udp_cb, 0);
    assert(uid == 0);
    assert(s5_net_udp_sendto(uid, 0x0236A8C0u, 9000u, "KCP_PKT", 7u) == 7);

    S5NetUdpDgramHdr udh = { 0x0536A8C0u, 45678u, 0u };
    const char *upay = "KCP_ECHO";
    uint32_t ulen = (uint32_t)sizeof(udh) + 8u;
    uint32_t upos = hdr->rx_head;
    fh.type = S5_NET_MSG_UDP_RECV; fh.len = (uint16_t)ulen; fh.handle = uid;
    memcpy(rx + upos, &fh, sizeof(fh)); upos += (uint32_t)sizeof(fh);
    memcpy(rx + upos, &udh, sizeof(udh)); upos += (uint32_t)sizeof(udh);
    memcpy(rx + upos, upay, 8u); upos += (8u + 3u) & ~3u;
    hdr->rx_head = upos;

    assert(s5_net_poll() == 1);
    assert(s_udp_test_ip == 0x0536A8C0u && s_udp_test_port == 45678u);
    assert(s_udp_test_rx_len == 8u && memcmp(s_udp_test_rx, "KCP_ECHO", 8u) == 0);
    assert(s_udp_test_ticks == 1u);
    assert(s5_net_udp_close(uid) == S5_NET_OK);

    /* 3C. First-class Bluetooth layer (multi-listener, scan, adv, raw HCI) */
    s_bt_test_st_cnt = 0u; s_bt_test_adv_cnt = 0u; s_bt_test_hci_cnt = 0u;
    int btl1 = s5_bt_register_cb(bt_test_cb, 0);
    int btl2 = s5_bt_register_cb(bt_test_cb, 0);
    assert(btl1 >= 0 && btl2 >= 0 && btl1 != btl2);
    assert(s5_bt_set_enabled(1, S5_BT_FLAG_NONE) == S5_NET_OK);
    assert(s5_bt_scan_start(1u, 60u, 30u, S5_BT_SCAN_MODE_BLE) == S5_NET_OK);
    assert(s5_bt_adv_start("LumiMod-S5", (const uint8_t *)"\xFF\xFF", 2u, 200u) == S5_NET_OK);
    const uint8_t hci_rst[4] = { 0x01u, 0x03u, 0x0Cu, 0x00u };
    assert(s5_bt_hci_send(hci_rst, 4u) == S5_NET_OK);

    /* Simulate Linux pushing BT_STATUS + BT_ADV_EV + BT_HCI_RX -> BOTH listeners receive! */
    S5BtStatus btst;
    memset(&btst, 0, sizeof(btst));
    btst.enabled = 1u; btst.ready = 1u; btst.scanning = 1u;
    btst.local_addr[0] = 0xAAu; btst.local_addr[5] = 0x55u;
    uint32_t bpos = hdr->rx_head;
    fh.type = S5_NET_MSG_BT_STATUS; fh.len = (uint16_t)sizeof(btst); fh.handle = 0;
    memcpy(rx + bpos, &fh, sizeof(fh)); bpos += (uint32_t)sizeof(fh);
    memcpy(rx + bpos, &btst, sizeof(btst)); bpos += ((uint32_t)sizeof(btst) + 3u) & ~3u;

    S5BtAdvReport adv;
    memset(&adv, 0, sizeof(adv));
    adv.addr[0] = 0x11u; adv.addr[5] = 0x66u; adv.rssi = -54;
    strcpy(adv.name, "Phone-BLE");
    fh.type = S5_NET_MSG_BT_ADV_EV; fh.len = (uint16_t)sizeof(adv); fh.handle = 0;
    memcpy(rx + bpos, &fh, sizeof(fh)); bpos += (uint32_t)sizeof(fh);
    memcpy(rx + bpos, &adv, sizeof(adv)); bpos += ((uint32_t)sizeof(adv) + 3u) & ~3u;

    const uint8_t hci_ev[7] = { 0x04u, 0x0Eu, 0x04u, 0x01u, 0x03u, 0x0Cu, 0x00u };
    fh.type = S5_NET_MSG_BT_HCI_RX; fh.len = (uint16_t)sizeof(hci_ev); fh.handle = 0;
    memcpy(rx + bpos, &fh, sizeof(fh)); bpos += (uint32_t)sizeof(fh);
    memcpy(rx + bpos, hci_ev, sizeof(hci_ev)); bpos += ((uint32_t)sizeof(hci_ev) + 3u) & ~3u;
    hdr->rx_head = bpos;

    assert(s5_net_poll() == 3);
    assert(s_bt_test_st_cnt == 2u && s_bt_test_adv_cnt == 2u && s_bt_test_hci_cnt == 2u);
    assert(strcmp(s_bt_test_name, "Phone-BLE") == 0);
    S5BtStatus got_bt;
    assert(s5_bt_get_status(&got_bt) == S5_NET_OK && got_bt.ready == 1u && got_bt.local_addr[0] == 0xAAu);
    assert(s5_bt_scan_stop() == S5_NET_OK && s5_bt_adv_stop() == S5_NET_OK);
    assert(s5_bt_set_enabled(0, 0u) == S5_NET_OK);

    /* 3D. Plan A Zero-Copy Pool (TX alloc/send/free + RX direct pointer + async retain/release) */
    int zuid = s5_net_udp_open(2224u, S5_NET_UDP_FLAG_REUSEADDR, net_test_udp_cb, 0);
    assert(zuid >= 0);
    int32_t ts0 = -1, ts1 = -1;
    uint8_t *tb0 = (uint8_t *)s5_net_zc_tx_alloc(&ts0);
    uint8_t *tb1 = (uint8_t *)s5_net_zc_tx_alloc(&ts1);
    assert(tb0 != NULL && tb1 != NULL && ts0 >= 0 && ts1 >= 0 && ts0 != ts1);
    assert(hdr->zc_tx_owner[ts0] == S5_NET_ZC_PRODUCER && hdr->zc_tx_owner[ts1] == S5_NET_ZC_PRODUCER);
    s5_net_zc_tx_free(ts1);
    assert(hdr->zc_tx_owner[ts1] == S5_NET_ZC_FREE);
    memcpy(tb0, "ZC_UDP_TX_OK", 12u);
    assert(s5_net_zc_tx_send_udp(ts0, zuid, 0x0936A8C0u, 9999u, 12u) == 12);
    assert(hdr->zc_tx_owner[ts0] == S5_NET_ZC_INFLIGHT && hdr->zc_tx_pkts == 1u);
    assert(memcmp(s_mock_net_shm + S5_NET_ZC_TX_POOL_OFF + (uint32_t)ts0 * S5_NET_ZC_SLOT_SIZE, "ZC_UDP_TX_OK", 12u) == 0);

    /* Simulate Linux Zero-Copy RX slot #7 (auto-release) & slot #8 (async retain/release) */
    uint8_t *rx_slot7 = s_mock_net_shm + S5_NET_ZC_RX_POOL_OFF + 7u * S5_NET_ZC_SLOT_SIZE;
    memcpy(rx_slot7, "ZC_RX_AUTO", 10u);
    hdr->zc_rx_owner[7] = S5_NET_ZC_INFLIGHT;
    S5NetZcDesc zrd = { 7u, 10u, S5_NET_ZC_PROTO_UDP, 0u, 12345u, 0x0A36A8C0u, 0u };
    uint32_t zpos = hdr->rx_head;
    fh.type = S5_NET_MSG_ZC_RX; fh.len = (uint16_t)sizeof(zrd); fh.handle = zuid;
    memcpy(rx + zpos, &fh, sizeof(fh)); zpos += (uint32_t)sizeof(fh);
    memcpy(rx + zpos, &zrd, sizeof(zrd)); zpos += (uint32_t)sizeof(zrd);
    hdr->rx_head = zpos;
    s_udp_test_do_retain = 0;
    s_udp_test_last_ptr = 0;
    assert(s5_net_poll() == 1);
    assert(s_udp_test_last_ptr == rx_slot7); /* Exact direct Zero-Copy pointer! */
    assert(s_udp_test_rx_len == 10u && memcmp(s_udp_test_rx, "ZC_RX_AUTO", 10u) == 0);
    assert(hdr->zc_rx_owner[7] == S5_NET_ZC_FREE); /* Auto-released on callback return */

    uint8_t *rx_slot8 = s_mock_net_shm + S5_NET_ZC_RX_POOL_OFF + 8u * S5_NET_ZC_SLOT_SIZE;
    memcpy(rx_slot8, "ZC_RETAIN!", 10u);
    hdr->zc_rx_owner[8] = S5_NET_ZC_INFLIGHT;
    S5NetZcDesc zrd8 = { 8u, 10u, S5_NET_ZC_PROTO_UDP, 0u, 12346u, 0x0A36A8C0u, 0u };
    zpos = hdr->rx_head;
    fh.type = S5_NET_MSG_ZC_RX; fh.len = (uint16_t)sizeof(zrd8); fh.handle = zuid;
    memcpy(rx + zpos, &fh, sizeof(fh)); zpos += (uint32_t)sizeof(fh);
    memcpy(rx + zpos, &zrd8, sizeof(zrd8)); zpos += (uint32_t)sizeof(zrd8);
    hdr->rx_head = zpos;
    s_udp_test_do_retain = 1;
    s_udp_test_retained_slot = -1;
    assert(s5_net_poll() == 1);
    assert(s_udp_test_retained_slot == 8 && hdr->zc_rx_owner[8] == S5_NET_ZC_INFLIGHT);
    s5_net_zc_rx_release(8);
    assert(hdr->zc_rx_owner[8] == S5_NET_ZC_FREE);
    assert(s5_net_udp_close(zuid) == S5_NET_OK);
    assert(s5_bt_unregister_cb(btl1) == S5_NET_OK && s5_bt_unregister_cb(btl2) == S5_NET_OK);

    /* 3E. Network Stack v2: SHM_VERSION=2, UDP bound_port, WIFI_CTRL, BT_ADV_RAW, Plan B SEND_PHYS */
    assert(hdr->version == 2u && S5_NET_MAX_CONNS == 12u && S5_NET_INBOUND_MAX == 8u && S5_NET_MAX_UDP == 6u);

    /* Ephemeral UDP open (port 0) + S5NetUdpAck bound_port propagation */
    int euid = s5_net_udp_open(0u, S5_NET_UDP_FLAG_REUSEADDR, net_test_udp_cb, 0);
    assert(euid == 0 && s5_net_udp_get_port(euid) == 0u);
    S5NetUdpAck uack = { 0, 49152u, 0u };
    uint32_t vpos = hdr->rx_head;
    fh.type = S5_NET_MSG_UDP_ACK; fh.len = (uint16_t)sizeof(uack); fh.handle = euid;
    memcpy(rx + vpos, &fh, sizeof(fh)); vpos += (uint32_t)sizeof(fh);
    memcpy(rx + vpos, &uack, sizeof(uack)); vpos += (uint32_t)sizeof(uack);
    hdr->rx_head = vpos;
    assert(s5_net_poll() == 1);
    assert(s5_net_udp_get_port(euid) == 49152u);

    /* Standalone Wi-Fi AP controller & raw 31B BLE ADV + ScanRsp */
    S5NetWifiCtrlReq wreq;
    memset(&wreq, 0, sizeof(wreq));
    wreq.mode = S5_NET_WIFI_MODE_AP;
    wreq.channel = 6u;
    strcpy(wreq.ssid, "LUMIX-S5-LAB");
    strcpy(wreq.psk, "12345678");
    assert(s5_net_wifi_ctrl(&wreq) == S5_NET_OK);
    wreq.mode = 99u;
    assert(s5_net_wifi_ctrl(&wreq) == S5_NET_ERR_INVAL);

    uint8_t raw_adv[31] = { 0x02u, 0x01u, 0x06u };
    uint8_t raw_sr[9]   = { 0x08u, 0x09u, 'D', 'C', '-', 'S', '9', 0x0Au, 0x01u };
    assert(s5_bt_adv_raw(1u, 100u, raw_adv, 31u, raw_sr, 9u) == S5_NET_OK);
    assert(s5_bt_adv_raw(1u, 100u, raw_adv, 32u, raw_sr, 9u) == S5_NET_ERR_INVAL);

    /* Plan B SEND_PHYS: strict DRAM whitelist + TCP/UDP handle=0 disambiguation */
    S5NetAcceptEv aev0 = { 0, 0x0336A8C0u, 54322u, 0u };
    vpos = hdr->rx_head;
    fh.type = S5_NET_MSG_ACCEPT_EV; fh.len = (uint16_t)sizeof(aev0); fh.handle = 0;
    memcpy(rx + vpos, &fh, sizeof(fh)); vpos += (uint32_t)sizeof(fh);
    memcpy(rx + vpos, &aev0, sizeof(aev0)); vpos += (uint32_t)sizeof(aev0);
    hdr->rx_head = vpos;
    assert(s5_net_poll() == 1 && s_net_test_cid == 0);

    S5NetSendPhysDesc pd;
    memset(&pd, 0, sizeof(pd));
    pd.len = 4096u; pd.token = 0x11223344u; pd.proto = S5_NET_ZC_PROTO_TCP;
    /* Hard-reject EEPROM, MMIO, Linux RAM, SHM, unaligned */
    pd.phys_addr = 0x062E0000u; assert(s5_net_send_phys(0, &pd) == S5_NET_ERR_INVAL);
    pd.phys_addr = 0x7F000000u; assert(s5_net_send_phys(0, &pd) == S5_NET_ERR_INVAL);
    pd.phys_addr = 0x80200000u; assert(s5_net_send_phys(0, &pd) == S5_NET_ERR_INVAL);
    pd.phys_addr = 0x87A00000u; assert(s5_net_send_phys(0, &pd) == S5_NET_ERR_INVAL);
    pd.phys_addr = 0x10E00004u; assert(s5_net_send_phys(0, &pd) == S5_NET_ERR_INVAL);
    /* Accept Bank-0 Low-VA, PB3 fallback, and Bank-1 */
    pd.phys_addr = 0x10E00000u; assert(s5_net_send_phys(0, &pd) == S5_NET_OK);
    pd.phys_addr = 0x07A60000u; assert(s5_net_send_phys(0, &pd) == S5_NET_OK);
    pd.proto = S5_NET_ZC_PROTO_UDP; pd.peer_ipv4_be = 0x0336A8C0u; pd.peer_port = 5004u;
    pd.phys_addr = 0x42000000u; assert(s5_net_send_phys(0, &pd) == S5_NET_OK);

    /* Both TCP handle 0 and UDP handle 0 receive their own PHYS_DONE via proto field */
    s_tcp_phys_done_tok = 0u; s_tcp_phys_done_res = 0;
    s_udp_phys_done_tok = 0u; s_udp_phys_done_res = 0;
    S5NetSendPhysDone dn_tcp = { 0xAAAA0001u, 4096, S5_NET_ZC_PROTO_TCP, { 0, 0, 0 } };
    S5NetSendPhysDone dn_udp = { 0xBBBB0002u, 2048, S5_NET_ZC_PROTO_UDP, { 0, 0, 0 } };
    vpos = hdr->rx_head;
    fh.type = S5_NET_MSG_SEND_PHYS_DONE; fh.len = (uint16_t)sizeof(dn_tcp); fh.handle = 0;
    memcpy(rx + vpos, &fh, sizeof(fh)); vpos += (uint32_t)sizeof(fh);
    memcpy(rx + vpos, &dn_tcp, sizeof(dn_tcp)); vpos += (uint32_t)sizeof(dn_tcp);
    fh.type = S5_NET_MSG_SEND_PHYS_DONE; fh.len = (uint16_t)sizeof(dn_udp); fh.handle = 0;
    memcpy(rx + vpos, &fh, sizeof(fh)); vpos += (uint32_t)sizeof(fh);
    memcpy(rx + vpos, &dn_udp, sizeof(dn_udp)); vpos += (uint32_t)sizeof(dn_udp);
    hdr->rx_head = vpos;
    assert(s5_net_poll() == 2);
    assert(s_tcp_phys_done_tok == 0xAAAA0001u && s_tcp_phys_done_res == 4096);
    assert(s_udp_phys_done_tok == 0xBBBB0002u && s_udp_phys_done_res == 2048);
    assert(s5_net_tcp_close(0) == S5_NET_OK);
    assert(s5_net_udp_close(euid) == S5_NET_OK);

    /* 4. Multi-plugin refcount + Disable -> ICC DISABLE kick & back to 0 overhead */
    assert(s5_net_set_enabled(1) == S5_NET_OK); /* refcnt 1 -> 2 */
    assert(s5_net_set_enabled(0) == S5_NET_OK); /* refcnt 2 -> 1 (must stay enabled!) */
    assert(s5_net_is_enabled() == 1 && hdr->rtos_enabled == 1u);
    assert(s5_net_set_enabled(0) == S5_NET_OK); /* refcnt 1 -> 0 -> ICC_DISABLE */
    assert(v_icc_last_op == S5_NET_ICC_DISABLE && s5_net_is_enabled() == 0);
    assert(hdr->rtos_enabled == 0u);

    /* s5_net_shutdown() unconditionally tears down even with refcnt > 1 */
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    s5_net_shutdown();
    assert(s5_net_is_enabled() == 0 && hdr->rtos_enabled == 0u);

    /* 5. Plain DEVKIT_BASE foolproof guard: polling without s5netd re-trips fuse;
     *    legacy LXNT marker without C3LD MUST still be refused with 0 ICC kicks! */
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = 0u;
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    hdr->linux_ready = 0u;
    uint32_t kicks_before = v_icc_kicks;
    for (int t = 0; t < 310 && s5_net_is_enabled(); ++t) {
        (void)s5_net_poll();
    }
    assert(s5_net_is_enabled() == 0);
    assert(hdr->rtos_enabled == 0u);
    assert(v_icc_kicks - kicks_before == 2u);
    assert(s5_net_get_status(&nd_st) == S5_NET_ERR_NO_DAEMON);
    assert(nd_st.enabled == 0u && nd_st.linux_ready == 0u);
    uint32_t kicks_locked = v_icc_kicks;
    assert(s5_net_set_enabled(1) == S5_NET_ERR_NO_DAEMON);
    assert(v_icc_kicks == kicks_locked);
    /* Legacy DEVKIT_NET LXNT marker without C3LD MUST be refused (no fallback!) */
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = S5_NET_BOOT_MARKER_MAGIC;
    assert(s5_net_set_enabled(1) == S5_NET_ERR_NO_DAEMON);
    assert(v_icc_kicks == kicks_locked && v_c3_kicks == 0u);
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = 0u;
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

uint32_t s5_plugin_catalog_count(void) {
    return g_plugin_ledger.listed_count;
}

int s5_plugin_catalog_get(uint32_t idx, S5PluginCatalogEntry *out_entry) {
    if (!out_entry || idx >= g_plugin_ledger.listed_count) return S5_ERR_INVAL;
    memset(out_entry, 0, sizeof(*out_entry));
    strncpy(out_entry->name, g_plugin_ledger.records[idx].name, S5_PLUGIN_NAME_MAX - 1u);
    out_entry->enabled = (g_plugin_ledger.records[idx].status == S5_PLG_OK) ? 1u : 0u;
    out_entry->in_list_txt = 1u;
    out_entry->ledger_slot = (int8_t)idx;
    return S5_OK;
}

int s5_plugin_catalog_find(const char *name) {
    if (!name) return -1;
    for (uint32_t i = 0u; i < g_plugin_ledger.listed_count; ++i) {
        if (strcmp(g_plugin_ledger.records[i].name, name) == 0) return (int)i;
    }
    return -1;
}

uint32_t s5_plugin_catalog_snapshot(S5PluginCatalogEntry *out_buf, uint32_t max_entries) {
    uint32_t cnt = g_plugin_ledger.listed_count;
    if (cnt > max_entries) cnt = max_entries;
    for (uint32_t i = 0u; i < cnt; ++i)
        (void)s5_plugin_catalog_get(i, &out_buf[i]);
    return cnt;
}

int s5_plugin_catalog_scan_sd(void) { return 0; }
int s5_plugin_list_save(void) { return S5_OK; }
void s5_plugin_list_wait_idle(void) {}
int s5_plugin_catalog_set_enabled(const char *name, int enable) {
    (void)enable;
    return s5_plugin_catalog_find(name);
}
int s5_plugin_catalog_move(const char *name, int delta) {
    int ci = s5_plugin_catalog_find(name);
    if (ci < 0) return S5_ERR_INVAL;
    uint32_t idx = (uint32_t)ci;
    if ((delta < 0 && idx == 0u) || (delta > 0 && idx + 1u >= g_plugin_ledger.listed_count))
        return S5_ERR_INVAL;
    return (int)((delta < 0) ? (idx - 1u) : (idx + 1u));
}
int s5_plugin_catalog_needs_reboot(void) { return 0; }

static S5PtpHdr v_ptp_cmd;
static S5PtpHdr v_ptp_resp;
static uint8_t  v_ptp_stage[4096];
static uint8_t  v_ptp_tx_buf[16384]; /* >= 12 B PTP header + full 4 KiB stage/ring payload */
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

static int s_log_reent_rc = 0;
static void test_log_hdr_reent_cb(char *buf, uint32_t *pos, uint32_t cap) {
    s5_fmt_str(buf, pos, cap, "S5_CORE_V3_UI_OK\nhdr=1\n");
    s_log_reent_rc = s5_log_flush_sd(); /* Re-entrant flush MUST return S5_ERR_BUSY */
}

static const S5SysSvc s_test_sys_v1 = {
    .version          = 1u,
    .struct_size      = (uint32_t)(offsetof(S5SysSvc, hw_cold_reboot) + sizeof(((S5SysSvc *)0)->hw_cold_reboot)),
    .dcache_clean     = s5_dcache_clean,
    .dcache_clean_inv = s5_dcache_clean_inv,
    .icache_sync_smp  = s5_icache_sync_smp,
    .yield_ms         = s5_yield_ms,
    .tick_ms          = s5_sys_tick_ms,
    .log_str          = s5_log_str,
    .trace_push       = 0,
    .fw_sha256        = 0,
    .hw_cold_reboot   = 0,
};

static const S5SysSvc s_test_sys_v2 = {
    .version          = 2u,
    .struct_size      = (uint32_t)(offsetof(S5SysSvc, log_flush) + sizeof(((S5SysSvc *)0)->log_flush)),
    .dcache_clean     = s5_dcache_clean,
    .dcache_clean_inv = s5_dcache_clean_inv,
    .icache_sync_smp  = s5_icache_sync_smp,
    .yield_ms         = s5_yield_ms,
    .tick_ms          = s5_sys_tick_ms,
    .log_str          = s5_log_str,
    .trace_push       = 0,
    .fw_sha256        = 0,
    .hw_cold_reboot   = 0,
    .log_is_enabled   = s5_log_is_enabled,
    .log_flush        = s5_log_flush_sd,
};

static const S5HookSvc s_test_hk_v1 = {
    .version           = 1u,
    .struct_size       = (uint32_t)sizeof(S5HookSvc),
    .hook_bl           = s5_hook_bl,
    .hook_inline       = s5_hook_inline,
    .hook_remove       = s5_hook_remove,
    .hook_active_count = s5_hook_active_count,
};

static const void *test_query_svc_v1(uint32_t fourcc, uint32_t min_ver) {
    (void)min_ver;
    if (fourcc == S5_SVC_SYS)  return &s_test_sys_v1;
    if (fourcc == S5_SVC_HOOK) return &s_test_hk_v1;
    return 0;
}

static const void *test_query_svc_v2(uint32_t fourcc, uint32_t min_ver) {
    (void)min_ver;
    if (fourcc == S5_SVC_SYS)  return &s_test_sys_v2;
    if (fourcc == S5_SVC_HOOK) return &s_test_hk_v1;
    return 0;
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

    /* 2. Global Debug Log toggle (default OFF) + persistent ring log + unified A:\S5_DK.LOG */
    assert(s5_log_is_enabled() == 0);
    s5_log_str("[test] suppressed_while_off\n");
    char log_out[256];
    uint32_t seq = 0u;
    uint32_t ln = s5_log_read_linear(log_out, sizeof(log_out) - 1u, &seq);
    log_out[ln] = '\0';
    assert(strstr(log_out, "suppressed_while_off") == 0);

    vsd_reset();
    s5_heap_init();
    s5_kv_init(0u);
    assert(s5_log_flush_sd() == S5_OK);
    assert(!s5_file_exists("A:\\S5_DK.LOG")); /* Default OFF must write 0 SD log files */

    s5_log_set_enabled(1);
    assert(s5_log_is_enabled() == 1);
    S5_LOG("[test] line1\n");
    S5_LOG("[test] line2\n");
    ln = s5_log_read_linear(log_out, sizeof(log_out) - 1u, &seq);
    log_out[ln] = '\0';
    assert(seq >= 2u && strstr(log_out, "[test] line2") != 0);

    /* Unified SD log flush: re-entrancy guard (S5_ERR_BUSY), Drive B: routing, wrapped 4K ring, & shutdown */
    s5_ui_init();
    s5_ui_finalize_boot();
    s5_log_set_boot_drive(0u);
    s5_log_register_header_cb(test_log_hdr_reent_cb);
    s_log_reent_rc = 0;
    assert(s5_log_flush_sd() == S5_OK);
    assert(s_log_reent_rc == S5_ERR_BUSY);
    assert(s5_file_exists("A:\\S5_DK.LOG"));
    assert(!s5_file_exists("A:\\S5_UI.LOG"));
    {
        char dk_buf[8192];
        uint32_t dk_got = 0u;
        assert(s5_file_read_all("A:\\S5_DK.LOG", dk_buf, sizeof(dk_buf) - 1u, &dk_got) == S5_OK);
        dk_buf[dk_got] = '\0';
        assert(strstr(dk_buf, "S5_CORE_V3_UI_OK\nhdr=1\n") != 0);
        assert(strstr(dk_buf, "=== S5_UI_DIAG ===") != 0);
        assert(strstr(dk_buf, "=== S5_RING_LOG ===") != 0);
        assert(strstr(dk_buf, "[test] line2") != 0);
    }

    /* Drive B: primary routing + full 4096 B wrapped ring buffer fits safely in 8192 B unified file */
    s5_log_set_boot_drive(1u);
    assert(s5_log_get_boot_drive() == 1u);
    for (uint32_t wi = 0u; wi < 40u; ++wi)
        S5_LOG("[wrap] 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ABCDEF\n");
    S5_LOG("[wrap] TAIL_MARKER\n");
    assert(s5_log_flush_sd() == S5_OK);
    assert(s5_file_exists("B:\\S5_DK.LOG"));
    {
        char dk_b[8192];
        uint32_t dk_got = 0u;
        assert(s5_file_read_all("B:\\S5_DK.LOG", dk_b, sizeof(dk_b) - 1u, &dk_got) == S5_OK);
        dk_b[dk_got] = '\0';
        assert(dk_got < 8192u && strstr(dk_b, "TAIL_MARKER") != 0);
    }
    s5_log_set_boot_drive(0u);
    s5_log_register_header_cb(0);

    /* ABI v3.2 backward compatibility: v1 S5SysSvc vs v2 S5SysSvc + S5_SYS_LOG* / S5_API_LOG* helpers */
    {
        S5PluginCtx ctx_v1 = { S5_PLUGIN_ABI_MAJOR, 0u, 0, "v1.s5p", test_query_svc_v1, 0, 0 };
        S5PluginCtx ctx_v2 = { S5_PLUGIN_ABI_MAJOR, 0u, 0, "v2.s5p", test_query_svc_v2, 0, 0 };
        S5CoreApi api_v1, api_v2;
        assert(s5_plugin_bind_api(&ctx_v1, &api_v1) == 0);
        assert(api_v1.log_is_enabled == 0 && api_v1.log_flush == 0);
        assert(S5_SYS_LOG_ENABLED(&s_test_sys_v1) == 0);
        assert(s5_sys_log_flush(&s_test_sys_v1) == 0);
        assert(S5_API_LOG_ENABLED(&api_v1) == 0);
        assert(s5_api_log_flush(&api_v1) == 0);

        assert(s5_plugin_bind_api(&ctx_v2, &api_v2) == 0);
        assert(api_v2.log_is_enabled == s5_log_is_enabled && api_v2.log_flush == s5_log_flush_sd);
        assert(S5_SYS_LOG_ENABLED(&s_test_sys_v2) == 1);
        assert(S5_API_LOG_ENABLED(&api_v2) == 1);
        S5_API_LOG(&api_v2, "[abi_v2] ok\n");
        assert(s5_api_log_flush(&api_v2) == S5_OK);

        /* Pre-v3.2 truncated S5CoreApi struct_size guard */
        api_v2.struct_size = (uint32_t)(offsetof(S5CoreApi, file_size64) + sizeof(api_v2.file_size64));
        assert(S5_API_LOG_ENABLED(&api_v2) == 0);
    }

    /* KV persistence + early preload + empty-KV mod_count hygiene + reset-defaults always restores OFF (0) */
    assert(s5_ui_cfg_save() >= 0);
    s5_log_set_enabled(0);
    s5_kv_init(0u);
    s5_log_load_cfg();
    assert(s5_log_is_enabled() == 1);
    s5_ui_init();
    s5_ui_finalize_boot(); /* registers 0xF005 while s_log_enabled==1; default_val MUST stay 0 */
    s5_ui_reset_defaults();
    assert(s5_log_is_enabled() == 0);

    /* s5_log_load_cfg() on empty KV must NOT create an empty __core__ mod slot */
    vsd_reset();
    s5_kv_init(0u);
    assert(g_kv_state.mod_count == 0u);
    s5_log_load_cfg();
    assert(g_kv_state.mod_count == 0u && s5_log_is_enabled() == 0);

    /* Non-empty KV without _ui.61445 (pre-v3.2 upgrade) & with _ui.61445=0 must both resolve to OFF */
    {
        S5KvHandle mh = s5_kv_open_internal("legacy_p", 0u);
        assert(mh != S5_KV_INVALID_HANDLE);
        assert(s5_kv_set_i32(mh, "foo", 42) == S5_KV_OK);
        assert(s5_kv_flush() == S5_KV_OK);
        s5_log_set_enabled(1);
        s5_kv_init(0u);
        s5_log_load_cfg();
        assert(s5_log_is_enabled() == 0);

        s5_ui_init();
        s5_ui_finalize_boot();
        s5_log_set_enabled(0);
        assert(s5_ui_cfg_save() >= 0); /* saves _ui.61445 = 0 */
        s5_log_set_enabled(1);
        s5_kv_init(0u);
        s5_log_load_cfg();
        assert(s5_log_is_enabled() == 0);
    }

    /* s5_log_disable_sd() blocks SD flush while keeping pure-RAM ring log alive (dram_sleep path);
     * s5_log_shutdown() and s5_log_shutdown_poweroff() both disable logging & clear callbacks cleanly */
    vsd_reset();
    s5_log_set_boot_drive(0u);
    s5_log_set_enabled(1);
    s5_log_disable_sd();
    S5_LOG("[pwr_off_ram] alive\n");
    assert(s5_log_flush_sd() == S5_OK);
    assert(!s5_file_exists("A:\\S5_DK.LOG")); /* SD flush blocked during dram_sleep */
    ln = s5_log_read_linear(log_out, sizeof(log_out) - 1u, &seq);
    log_out[ln] = '\0';
    assert(strstr(log_out, "[pwr_off_ram] alive") != 0);
    s5_log_shutdown_poweroff();
    assert(s5_log_is_enabled() == 0);

    s5_log_set_boot_drive(0u);
    s5_log_set_enabled(1);
    s5_log_shutdown();
    assert(s5_log_is_enabled() == 0);
    s5_log_set_boot_drive(0u); /* Re-arm SD logging for DevLink tests below */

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

    /* LOG_READ (0x9D03) MUST be denied for src=0/1/2 when OFF (even if A:\S5_DK.LOG exists on SD) */
    s5_log_set_boot_drive(0u);
    s5_log_set_enabled(1);
    S5_LOG("[devlink_test] ok\n");
    assert(s5_log_flush_sd() == S5_OK);
    assert(s5_file_exists("A:\\S5_DK.LOG"));

    s5_log_set_enabled(0);
    v_ptp_tx_len = 0u; v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_PING, 18u, 0u, 0u, 0u);
    {
        S5DevLinkInfo pi_off;
        memcpy(&pi_off, v_ptp_tx_buf + 12u, sizeof(pi_off));
        assert(pi_off.ring_log_seq == 0u);
    }
    dl_complete_data_in();
    dl_complete_resp();

    for (uint32_t src_off = 0u; src_off <= 2u; ++src_off) {
        v_ptp_resp_cnt = 0u;
        dl_send_cmd(S5_PTP_OP_LOG_READ, 19u + src_off, src_off, 0u, 0u);
        assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_ACCESS_DENIED);
        dl_complete_resp();
    }

    /* When ON: PING.ring_log_seq > 0, src=0 returns ring payload, src=1/2 return unified S5_DK.LOG, src=3 invalid */
    s5_log_set_enabled(1);
    v_ptp_tx_len = 0u; v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_PING, 22u, 0u, 0u, 0u);
    {
        S5DevLinkInfo pi_on;
        memcpy(&pi_on, v_ptp_tx_buf + 12u, sizeof(pi_on));
        assert(pi_on.ring_log_seq > 0u);
    }
    dl_complete_data_in();
    dl_complete_resp();

    v_ptp_tx_len = 0u; v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_LOG_READ, 23u, 0u, 0u, 0u);
    assert(v_ptp_tx_len > 12u && v_ptp_tx_len < sizeof(v_ptp_tx_buf));
    v_ptp_tx_buf[v_ptp_tx_len] = '\0';
    assert(strstr((const char *)(v_ptp_tx_buf + 12u), "[devlink_test] ok") != 0);
    dl_complete_data_in();
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK);
    dl_complete_resp();

    for (uint32_t src_i = 1u; src_i <= 2u; ++src_i) {
        v_ptp_tx_len = 0u; v_ptp_resp_cnt = 0u;
        dl_send_cmd(S5_PTP_OP_LOG_READ, 23u + src_i, src_i, 0u, 0u);
        assert(v_ptp_tx_len > 12u && v_ptp_tx_len < sizeof(v_ptp_tx_buf));
        v_ptp_tx_buf[v_ptp_tx_len] = '\0';
        assert(strstr((const char *)(v_ptp_tx_buf + 12u), "=== S5_UI_DIAG ===") != 0);
        dl_complete_data_in();
        assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK);
        dl_complete_resp();
    }

    /* Fallback to B:\S5_DK.LOG when A:\S5_DK.LOG is absent */
    assert(s5_file_unlink("A:\\S5_DK.LOG") == S5_OK);
    assert(s5_file_write_all("B:\\S5_DK.LOG", "B_SLOT_UNIFIED\n", 15u) == S5_OK);
    v_ptp_tx_len = 0u; v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_LOG_READ, 26u, 1u, 0u, 0u);
    assert(v_ptp_tx_len == 12u + 15u && memcmp(v_ptp_tx_buf + 12u, "B_SLOT_UNIFIED\n", 15u) == 0);
    dl_complete_data_in();
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_OK);
    dl_complete_resp();

    v_ptp_resp_cnt = 0u;
    dl_send_cmd(S5_PTP_OP_LOG_READ, 27u, 3u, 0u, 0u);
    assert(v_ptp_resp_cnt == 1u && v_ptp_resp.opcode == S5_PTP_RC_INVALID_PARAM);
    dl_complete_resp();
    s5_log_set_enabled(0);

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
    s5_wr_u32le(buf + 0x44u, fmt_48);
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

/* Real V2.90 aspect-ratio layouts, including the nominal 4:3 LL height. */
static void test_highres_jpeg_layouts(void) {
    const struct { uint32_t w, h, pitch, estimate_h; } layouts[] = {
        {10656u, 8000u, 14592u, 2672u},
        {12000u, 6736u, 14592u, 2248u},
        {8000u, 8000u, 10496u, 2672u},
        {7552u, 5662u, 10496u, 1888u},
        {7552u, 5664u, 10496u, 1888u},
        {8496u, 4784u, 10496u, 1600u},
        {5664u, 5664u, 6400u, 1888u},
    };
    uint8_t param[0x80];
    S5CduRawInfo raw;
    S5CduFrame frame;
    for (uint32_t i = 0u; i < sizeof(layouts) / sizeof(layouts[0]); ++i) {
        uint32_t w = layouts[i].w, h = layouts[i].h, pitch = layouts[i].pitch;
        uint32_t pitch3 = pitch * 3u;
        uint32_t phase0_h = (h + 2u) / 3u;
        for (uint32_t bank = 0u; bank < 2u; ++bank) {
            uint32_t y = bank ? 0x40000000u : 0x30000000u;
            uint32_t c = y + pitch * h + 128u;
            S5CduTracker tracker = { 0 };
            S5CduPlan plan;
            uint8_t visits[8000] = { 0 };
            build_mock_cdu_param(param, bank, y, c, w, layouts[i].estimate_h,
                                 pitch3, pitch3, 1u, 1u, UINT32_MAX);
            s5_cdu_decode_raw_for_effects(param, &raw, S5_PHOTO_FLAG_96MP_JPEG);
            assert(raw.hires_step == 0u);
            s5_cdu_decode_raw_for_effects(param, &raw, S5_PHOTO_FLAG_HIGHRES_JPEG);
            assert(raw.hires_flags == S5_PHOTO_FLAG_HIGHRES_JPEG && raw.est_k == 3u);
            assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &frame) == S5_CDU_MAP_OK);
            assert(frame.bake_h == phase0_h && frame.y_cached == !bank && frame.c_cached == !bank);
            assert(frame.y_va == (y | (bank ? 0x80000000u : 0u)));
            assert(frame.c_va == (c | (bank ? 0x80000000u : 0u)));
            s5_cdu_plan_pass(&tracker, &frame, 1u, 1, NULL, NULL, &plan);
            assert(plan.action == S5_CDU_ACT_BAKE_EST && plan.slice_count == 1u);
            assert(plan.phys_h == (w == 7552u ? 5662u : h));
            for (uint32_t row = 0u; row < plan.slices[0].h; ++row)
                visits[row * 3u]++;
            s5_cdu_commit_pass(&tracker, &frame, &plan, 1u, 0x1234u);

            build_mock_cdu_param(param, bank, y, c, w, h, pitch, pitch, 1u, 0u, 0x01800000u);
            s5_cdu_decode_raw_for_effects(param, &raw, S5_PHOTO_FLAG_HIGHRES_JPEG);
            assert(raw.hires_height == h && raw.hires_step == 1u);
            assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &frame) == S5_CDU_MAP_OK);
            s5_cdu_plan_pass(&tracker, &frame, 1u, 1, NULL, NULL, &plan);
            assert(plan.action == S5_CDU_ACT_BAKE_REMAINDER && plan.phys_h == h);
            for (uint32_t s = 0u; s < plan.slice_count; ++s) {
                const S5CduSlice *slice = &plan.slices[s];
                for (uint32_t row = 0u; row < slice->h; ++row) {
                    uint32_t physical = slice->phys_row0 + row * slice->phys_step;
                    assert(physical < h);
                    visits[physical]++;
                }
            }
            for (uint32_t row = 0u; row < h; ++row)
                assert(visits[row] == 1u);
            s5_cdu_commit_pass(&tracker, &frame, &plan, 1u, 0x1234u);
            s5_cdu_plan_pass(&tracker, &frame, 1u, 1, NULL, NULL, &plan);
            assert(plan.action == S5_CDU_ACT_SKIP_DUP);
        }
    }

    /* A synthetic tight 1:1 XL pitch must bypass both passes, including padded estimate rows. */
    build_mock_cdu_param(param, 0u, 0x30000000u, 0x38000000u, 8000u, 2672u,
                         24192u, 24192u, 1u, 1u, UINT32_MAX);
    s5_cdu_decode_raw_for_effects(param, &raw, S5_PHOTO_FLAG_HIGHRES_JPEG);
    assert(raw.hires_step == 0u);
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &frame) == S5_CDU_MAP_ERR_GEOM);

    /* Each plane is checked through its final row before either estimate plane is written. */
    build_mock_cdu_param(param, 0u, 0x30000000u, 0x30000000u + 7998u * 10496u + 8000u,
                         8000u, 2672u, 31488u, 31488u, 1u, 1u, UINT32_MAX);
    s5_cdu_decode_raw_for_effects(param, &raw, S5_PHOTO_FLAG_HIGHRES_JPEG);
    assert(raw.hires_step == 3u);
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &frame) == S5_CDU_MAP_ERR_ADDR);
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

    /* XL 3:2: real V2.90 padded pitch, rate-control clamp, and opt-in per effect. */
    const uint32_t xl_y = 0x30000000u, xl_c = 0x36F54080u;
    build_mock_cdu_param(ph_buf, 0u, xl_y, xl_c, 12000u, 2672u, 43776u, 43776u, 1u, 1u, 0xFFFFFFFFu);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(pctx.calls_a == 2u && pctx.calls_b == 1u);

    MockPhotoEffectCtx xl_ctx = { 0 };
    S5PhotoEffectSpec xl_spec = spec_a;
    xl_spec.flags |= S5_PHOTO_FLAG_96MP_JPEG;
    xl_spec.ctx = &xl_ctx;
    S5PhotoHandle hx = s5_photo_register(&xl_spec);
    assert(hx >= 0);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(xl_ctx.calls_a == 1u && xl_ctx.last_action_a == S5_PHOTO_ACT_BAKE_EST);
    s5_cdu_decode_raw(ph_buf, &raw);
    assert(raw.est_k == 3u && raw.nat_stride == 14592u);
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_OK);
    assert(fr.bake_h == 2667u && fr.c_h == 2667u);
    assert(s5_cdu_validate_and_map(&raw, 1024u, 512u, &fr) == S5_CDU_MAP_ERR_GEOM);

    build_mock_cdu_param(ph_buf, 0u, xl_y, xl_c, 12000u, 8000u, 14592u, 14592u, 1u, 1u, 12368896u);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(xl_ctx.calls_a == 2u && xl_ctx.last_action_a == S5_PHOTO_ACT_BAKE_REMAINDER &&
           xl_ctx.last_step_a == 3u && xl_ctx.last_slices_a == 2u);
    s5_photo_test_cdu_dispatch('B', ph_buf);
    assert(xl_ctx.calls_a == 2u && pctx.calls_a == 2u && pctx.calls_b == 1u);
    assert(s5_photo_unregister(hx) == 0);

    s5_cdu_decode_raw(ph_buf, &raw);
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_OK);
    assert(fr.bake_h == 8000u && fr.y_cached == 1 && fr.c_cached == 1);
    s5_wr_u32le(ph_buf + 0x08u, xl_y + 32u);
    s5_cdu_decode_raw(ph_buf, &raw);
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_ERR_ADDR);
    s5_wr_u32le(ph_buf + 0x08u, 0x3F000000u);
    s5_cdu_decode_raw(ph_buf, &raw);
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_ERR_ADDR);
    build_mock_cdu_param(ph_buf, 0u, xl_y, xl_c, 12000u, 8000u, 12032u, 12032u, 1u, 1u, 12368896u);
    s5_cdu_decode_raw(ph_buf, &raw);
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_ERR_GEOM);

    /* A subsequent RAW+FINE capture used the same geometry in uncached Bank 1. */
    build_mock_cdu_param(ph_buf, 0u, 0x40000000u, 0x46F54080u,
                         12000u, 8000u, 14592u, 14592u, 1u, 0u, 21609984u);
    s5_cdu_decode_raw(ph_buf, &raw);
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_OK);
    assert(fr.y_va == 0xC0000000u && fr.c_va == 0xC6F54080u && !fr.y_cached && !fr.c_cached);
    raw.c_addr = 0xC6F54080u; /* Already an uncached alias. */
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_OK);
    assert(fr.c_va == 0xC6F54080u && !fr.c_cached);

    raw.c_addr = 0x80000000u - fr.c_bytes;
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_OK);
    raw.y_addr = raw.c_addr - 32u;
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_ERR_ADDR);
    raw.y_addr = 0x40000000u;
    raw.c_addr += 32u;
    assert(s5_cdu_validate_and_map_hires(&raw, 1024u, 512u, 1, &fr) == S5_CDU_MAP_ERR_ADDR);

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

static int host_dir_recurse_cb(const S5DirEntry *e, void *ctx) {
    (void)e;
    int *rc_out = (int *)ctx;
    *rc_out = s5_dir_list("A:\\MODS", host_dir_test_cb, 0);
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

    /* 6. Strict FAT32 8.3 & bounds rejection + recursion guard */
    int rec_rc = 0;
    assert(s5_dir_list("A:\\", host_dir_recurse_cb, &rec_rc) == 3);
    assert(rec_rc == S5_ERR_BUSY);
    assert(s5_dir_list(NULL, host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:\\", NULL, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("C:\\", host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:/MODS", host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:\\BAD.DIR", host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:\\TOOLONGDIR", host_dir_test_cb, &c) == S5_ERR_INVAL);
    assert(s5_dir_list("A:\\\\MODS", host_dir_test_cb, &c) == S5_ERR_INVAL);
    /* Defense-in-depth: MC801E.UPD factory-mode filename must ALWAYS be rejected */
    assert(s5_file_validate_83("A:\\MC801E.UPD") == S5_ERR_INVAL);
    assert(s5_file_validate_83("B:\\mc801e.upd") == S5_ERR_INVAL);
    assert(s5_file_validate_83("A:\\MC801.UPD") == S5_OK);
}

/* ============================================================================
 * Generic BLE L2CAP/ATT/GATT Server Host Verification (sdk/include/common/s5_ble_gatt.h)
 * ============================================================================ */
typedef struct {
    uint8_t  last_att[S5_GATT_MAX_PDU];
    uint32_t last_att_len;
    uint8_t  val[16];
    uint32_t val_len;
    uint16_t eff_mtu;
} GenericGattCtx;

static int generic_gatt_hci_tx(void *ctx, const uint8_t *h4, uint32_t len) {
    GenericGattCtx *c = (GenericGattCtx *)ctx;
    if (len >= 9u && h4[0] == 0x02u && ((h4[2] >> 4) & 3u) == 0u) {
        uint16_t l2_len = s5_gatt_rd16(h4 + 5u);
        uint16_t cid    = s5_gatt_rd16(h4 + 7u);
        if (cid == 0x0004u && l2_len <= sizeof(c->last_att) && 9u + l2_len <= len) {
            memcpy(c->last_att, h4 + 9u, l2_len);
            c->last_att_len = l2_len;
        }
    }
    return 0;
}

static int generic_gatt_on_read(void *ctx, uint16_t char_id, uint8_t *out, uint32_t cap) {
    GenericGattCtx *c = (GenericGattCtx *)ctx;
    if (char_id == 1u && cap >= c->val_len) {
        memcpy(out, c->val, c->val_len);
        return (int)c->val_len;
    }
    return 0;
}

static void generic_gatt_on_write(void *ctx, uint16_t char_id, const uint8_t *val, uint32_t len, int is_cmd) {
    GenericGattCtx *c = (GenericGattCtx *)ctx;
    (void)is_cmd;
    if (char_id == 1u && len <= sizeof(c->val)) {
        memcpy(c->val, val, len);
        c->val_len = len;
    }
}

static void generic_gatt_on_conn(void *ctx, uint32_t ev, uint32_t arg) {
    GenericGattCtx *c = (GenericGattCtx *)ctx;
    if (ev == S5_GATT_EV_MTU_CHANGED) c->eff_mtu = (uint16_t)arg;
    else if (ev == S5_GATT_EV_DISCONNECTED) c->eff_mtu = 0u;
}

static void test_ble_gatt_generic(void) {
    static const uint8_t k_svc[16] = {
        0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F,0x10
    };
    static const S5GattCharDef k_ch[1] = {
        { 1u, S5_GATT_PROP_READ | S5_GATT_PROP_WRITE | S5_GATT_PROP_NOTIFY, 1u,
          { 0x10,0x0F,0x0E,0x0D,0x0C,0x0B,0x0A,0x09,0x08,0x07,0x06,0x05,0x04,0x03,0x02,0x01 } }
    };
    S5GattServer g;
    GenericGattCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    memcpy(ctx.val, "PING", 4u);
    ctx.val_len = 4u;

    s5_gatt_init(&g, "LUMINOL", k_svc, k_ch, 1u,
                 generic_gatt_hci_tx, &ctx, generic_gatt_on_read, generic_gatt_on_write,
                 generic_gatt_on_conn, &ctx);

    uint8_t ev_conn[22] = { 0x04u, 0x3Eu, 0x13u, 0x01u, 0x00u, 0x40u, 0x00u, 0x01u, 0x00u };
    s5_gatt_on_hci_rx(&g, ev_conn, sizeof(ev_conn));
    assert(g.connected == 1u && g.conn_handle == 0x0040u);

    /* Inject ATT Exchange MTU (64) wrapped in HCI ACL + L2CAP CID 0x0004 */
    uint8_t acl[32];
    acl[0] = 0x02u; s5_gatt_wr16(acl + 1u, 0x0040u | (2u << 12));
    s5_gatt_wr16(acl + 3u, 7u); s5_gatt_wr16(acl + 5u, 3u); s5_gatt_wr16(acl + 7u, 0x0004u);
    acl[9] = S5_ATT_OP_MTU_REQ; s5_gatt_wr16(acl + 10u, 64u);
    s5_gatt_on_hci_rx(&g, acl, 12u);
    assert(ctx.last_att[0] == S5_ATT_OP_MTU_RSP && g.att_mtu == 64u && ctx.eff_mtu == 64u);

    /* ATT Write Request -> updates value & replies Write Response */
    s5_gatt_wr16(acl + 3u, 11u); s5_gatt_wr16(acl + 5u, 7u);
    acl[9] = S5_ATT_OP_WRITE_REQ; s5_gatt_wr16(acl + 10u, g.char_val_handles[0]);
    memcpy(acl + 12u, "PONG", 4u);
    s5_gatt_on_hci_rx(&g, acl, 16u);
    assert(ctx.last_att[0] == S5_ATT_OP_WRITE_RSP && memcmp(ctx.val, "PONG", 4u) == 0);

    /* ATT Read Request -> returns updated value */
    s5_gatt_wr16(acl + 3u, 7u); s5_gatt_wr16(acl + 5u, 3u);
    acl[9] = S5_ATT_OP_READ_REQ; s5_gatt_wr16(acl + 10u, g.char_val_handles[0]);
    s5_gatt_on_hci_rx(&g, acl, 12u);
    assert(ctx.last_att[0] == S5_ATT_OP_READ_RSP && ctx.last_att_len == 5u && memcmp(ctx.last_att + 1u, "PONG", 4u) == 0);

    /* Unsolicited Notify + Disconnect reset */
    uint8_t ntf[2] = { 0xABu, 0xCDu };
    assert(s5_gatt_notify(&g, 1u, ntf, 2u) == 0);
    assert(ctx.last_att[0] == S5_ATT_OP_NOTIFY && ctx.last_att[3] == 0xABu && ctx.last_att[4] == 0xCDu);
    uint8_t ev_disc[7] = { 0x04u, 0x05u, 0x04u, 0x00u, 0x40u, 0x00u, 0x13u };
    s5_gatt_on_hci_rx(&g, ev_disc, sizeof(ev_disc));
    assert(g.connected == 0u && g.conn_handle == 0xFFFFu && ctx.eff_mtu == 0u);
}

/* ============================================================================
 * LUMIX Lab BLE L2CAP/ATT/GATT Server Host Verification (s5_lab_ble_codec.h)
 * ============================================================================ */
typedef struct {
    uint8_t  last_att[S5_GATT_MAX_PDU];
    uint32_t last_att_len;
    uint32_t tx_frags;
    uint8_t  l2_buf[4u + S5_GATT_MAX_PDU];
    uint32_t l2_got;
    uint32_t l2_exp;
    uint8_t  key4[4];
    uint8_t  got_uuid[16];
    char     got_app_info[40];
    char     got_friendly[32];
    int      steps_mask;
    int      conn_ev_cnt;
    uint16_t eff_mtu;
    uint16_t last_l2_cid;
    uint8_t  last_cmd[16];
    uint32_t last_cmd_len;
} LabBleTestCtx;

static int lab_ble_test_hci_tx(void *io_ctx, const uint8_t *pkt, uint32_t len) {
    LabBleTestCtx *c = (LabBleTestCtx *)io_ctx;
    if (len >= 4u && pkt[0] == 0x01u) {
        assert(len <= sizeof(c->last_cmd));
        memcpy(c->last_cmd, pkt, len);
        c->last_cmd_len = len;
        return 0;
    }
    assert(len >= 5u && pkt[0] == 0x02u);
    uint16_t hf = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
    uint8_t pb = (uint8_t)((hf >> 12) & 0x03u);
    uint16_t dlen = (uint16_t)pkt[3] | ((uint16_t)pkt[4] << 8);
    assert(5u + dlen == len && dlen <= 27u);
    c->tx_frags++;
    if (pb == 0x00u) {
        assert(dlen >= 4u);
        uint16_t l2_len = (uint16_t)pkt[5] | ((uint16_t)pkt[6] << 8);
        uint16_t l2_cid = (uint16_t)pkt[7] | ((uint16_t)pkt[8] << 8);
        assert(l2_cid == 0x0004u || l2_cid == 0x0006u);
        c->last_l2_cid = l2_cid;
        c->l2_exp = 4u + l2_len;
        assert(c->l2_exp <= sizeof(c->l2_buf) && dlen <= sizeof(c->l2_buf));
        memcpy(c->l2_buf, pkt + 5u, dlen);
        c->l2_got = dlen;
    } else {
        assert(pb == 0x01u && c->l2_got + dlen <= sizeof(c->l2_buf));
        memcpy(c->l2_buf + c->l2_got, pkt + 5u, dlen);
        c->l2_got += dlen;
    }
    if (c->l2_got == c->l2_exp && c->l2_exp >= 4u) {
        c->last_att_len = c->l2_exp - 4u;
        assert(c->last_att_len <= sizeof(c->last_att));
        memcpy(c->last_att, c->l2_buf + 4u, c->last_att_len);
        c->l2_got = 0u;
        c->l2_exp = 0u;
    }
    return 0;
}

static int lab_ble_test_on_read(void *user_ctx, uint16_t char_id, uint8_t *out, uint32_t cap) {
    LabBleTestCtx *c = (LabBleTestCtx *)user_ctx;
    if (char_id == 1u && cap >= 4u) {
        memcpy(out, c->key4, 4u);
        c->steps_mask |= 1;
        return 4;
    }
    return 0;
}

static void lab_ble_test_on_write(void *user_ctx, uint16_t char_id, const uint8_t *data,
                                  uint32_t len, int is_cmd) {
    LabBleTestCtx *c = (LabBleTestCtx *)user_ctx;
    if (char_id == 2u && len == 20u && is_cmd) {
        uint8_t plain[20];
        s5_lumix_ble_descramble(c->key4, data, plain, 20u);
        assert(plain[0] == 0x10u);
        memcpy(c->got_uuid, plain + 1u, 16u);
        c->steps_mask |= 2;
    } else if (char_id == 3u && len == 32u && is_cmd) {
        memcpy(c->got_app_info, data, 32u);
        c->got_app_info[32] = '\0';
        c->steps_mask |= 4;
    } else if (char_id == 4u && len >= 4u && (len & 3u) == 0u && is_cmd) {
        uint8_t plain[40];
        assert(len <= sizeof(plain));
        s5_lumix_ble_descramble(c->key4, data, plain, len);
        uint8_t flen = plain[0];
        assert(flen < sizeof(c->got_friendly) && 1u + flen <= len);
        memcpy(c->got_friendly, plain + 1u, flen);
        c->got_friendly[flen] = '\0';
        c->steps_mask |= 8;
    }
}

static void lab_ble_test_on_conn(void *user_ctx, uint32_t ev, uint32_t arg) {
    LabBleTestCtx *c = (LabBleTestCtx *)user_ctx;
    c->conn_ev_cnt++;
    if (ev == S5_GATT_EV_MTU_CHANGED) c->eff_mtu = (uint16_t)arg;
}

static void lab_ble_inject_att(S5GattServer *g, uint16_t conn_h, const uint8_t *att, uint32_t att_len) {
    assert(att_len <= S5_GATT_MAX_PDU);
    uint8_t l2[4u + S5_GATT_MAX_PDU];
    s5_gatt_wr16(l2 + 0u, (uint16_t)att_len);
    s5_gatt_wr16(l2 + 2u, 0x0004u);
    memcpy(l2 + 4u, att, att_len);
    uint32_t total = 4u + att_len;
    uint32_t off = 0u;
    while (off < total) {
        uint32_t chunk = total - off;
        if (chunk > 27u) chunk = 27u; /* Simulate MT6630 27B LE ACL fragmentation */
        uint8_t hci[5u + 27u];
        hci[0] = 0x02u;
        uint16_t hf = (uint16_t)((conn_h & 0x0FFFu) | ((off == 0u) ? 0x2000u : 0x1000u));
        s5_gatt_wr16(hci + 1u, hf);
        s5_gatt_wr16(hci + 3u, (uint16_t)chunk);
        memcpy(hci + 5u, l2 + off, chunk);
        s5_gatt_on_hci_rx(g, hci, 5u + chunk);
        off += chunk;
    }
}

static void test_ble_gatt_lumix_lab(void) {
    uint8_t pub4[4] = { 0xAAu, 0xBBu, 0xCCu, 0xDDu };
    uint8_t adv[31], sr[31];
    assert(s5_lumix_build_adv_ind(adv, 1u, pub4) == 31u);
    assert(adv[0] == 0x02u && adv[1] == 0x01u && adv[2] == 0x06u);
    assert(adv[3] == 0x11u && adv[4] == 0x07u && adv[5] == 0x1Bu && adv[20] == 0x05u);
    assert(adv[21] == 0x09u && adv[22] == 0xFFu && adv[23] == 0x3Au && adv[24] == 0x00u);
    assert(adv[25] == 0x03u && adv[26] == 0x00u);
    assert(memcmp(adv + 27u, pub4, 4u) == 0);
    assert(s5_lumix_build_scan_rsp(sr, "DC-S9", 0x01u) == 9u);
    assert(sr[0] == 0x08u && sr[1] == 0x09u && memcmp(sr + 2u, "DC-S9\x0A\x01", 7u) == 0);

    static const uint8_t k_svc_le[16] = {
        0xAFu, 0xF8u, 0xB3u, 0xCDu, 0x7Au, 0xACu, 0x1Au, 0xBFu,
        0x6Au, 0x4Eu, 0x44u, 0x83u, 0x85u, 0x1Bu, 0xE7u, 0x1Fu
    };
    static const S5GattCharDef k_chars[5] = {
        { 1u, S5_GATT_PROP_READ, 0u,
          { 0x3Fu, 0xF4u, 0xF6u, 0xEDu, 0x1Fu, 0x6Du, 0xF1u, 0xBDu, 0xE9u, 0x43u, 0x2Fu, 0x92u, 0x03u, 0x72u, 0x9Cu, 0x23u } },
        { 2u, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
          { 0xEAu, 0x57u, 0x61u, 0x78u, 0xD8u, 0x48u, 0x0Fu, 0xA9u, 0xB6u, 0x4Eu, 0x44u, 0x59u, 0x7Fu, 0x2Eu, 0xF1u, 0xBFu } },
        { 3u, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
          { 0x32u, 0x19u, 0xDDu, 0x92u, 0x12u, 0x52u, 0xC9u, 0xB7u, 0x55u, 0x41u, 0xA7u, 0x5Au, 0x52u, 0x13u, 0x8Bu, 0xEDu } },
        { 4u, S5_GATT_PROP_WRITE_NR | S5_GATT_PROP_WRITE, 0u,
          { 0xFEu, 0x0Bu, 0x88u, 0xA3u, 0x61u, 0xFAu, 0xA7u, 0x99u, 0x18u, 0x4Du, 0x2Fu, 0x9Cu, 0xB6u, 0x97u, 0xA7u, 0x05u } },
        { 5u, S5_GATT_PROP_NOTIFY, 0u,
          { 0xDDu, 0x20u, 0xCCu, 0x99u, 0x9Fu, 0x0Cu, 0xF4u, 0x8Eu, 0x19u, 0x49u, 0xBCu, 0x80u, 0x74u, 0x3Au, 0xBAu, 0xDCu } },
    };

    S5GattServer g;
    LabBleTestCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.key4[0] = 0x12u; ctx.key4[1] = 0x34u; ctx.key4[2] = 0x56u; ctx.key4[3] = 0x78u;
    s5_gatt_init(&g, "DC-S9", k_svc_le, k_chars, 5u,
                 lab_ble_test_hci_tx, &ctx, lab_ble_test_on_read, lab_ble_test_on_write,
                 lab_ble_test_on_conn, &ctx);

    uint8_t ev_bufsz[10] = { 0x04u, 0x0Eu, 0x07u, 0x01u, 0x02u, 0x20u, 0x00u, 27u, 0x00u, 4u };
    s5_gatt_on_hci_rx(&g, ev_bufsz, sizeof(ev_bufsz));
    assert(g.le_acl_mtu == 27u && g.le_acl_max_pkts == 4u);

    uint8_t ev_conn[22] = { 0x04u, 0x3Eu, 0x13u, 0x01u, 0x00u, 0x40u, 0x00u, 0x01u, 0x00u };
    s5_gatt_on_hci_rx(&g, ev_conn, sizeof(ev_conn));
    assert(g.connected == 1u && g.conn_handle == 0x0040u);

    uint8_t mtu_req[3] = { S5_ATT_OP_MTU_REQ, 57u, 0u };
    lab_ble_inject_att(&g, 0x0040u, mtu_req, 3u);
    assert(ctx.last_att[0] == S5_ATT_OP_MTU_RSP && s5_gatt_rd16(ctx.last_att + 1u) == S5_GATT_SERVER_MTU);
    assert(g.att_mtu == 57u && ctx.eff_mtu == 57u);

    uint8_t grp_req[7] = { S5_ATT_OP_READ_GRP_REQ, 0x01u, 0x00u, 0xFFu, 0xFFu, 0x00u, 0x28u };
    lab_ble_inject_att(&g, 0x0040u, grp_req, 7u);
    assert(ctx.last_att[0] == S5_ATT_OP_READ_GRP_RSP && ctx.last_att[1] == 6u);
    grp_req[1] = 0x05u;
    lab_ble_inject_att(&g, 0x0040u, grp_req, 7u);
    assert(ctx.last_att[0] == S5_ATT_OP_READ_GRP_RSP && ctx.last_att[1] == 20u);
    assert(s5_gatt_rd16(ctx.last_att + 2u) == 0x0010u && memcmp(ctx.last_att + 6u, k_svc_le, 16u) == 0);

    uint8_t rd_type[7] = { S5_ATT_OP_READ_TYPE_REQ, 0x10u, 0x00u, 0xFFu, 0xFFu, 0x03u, 0x28u };
    lab_ble_inject_att(&g, 0x0040u, rd_type, 7u);
    assert(ctx.last_att[0] == S5_ATT_OP_READ_TYPE_RSP && ctx.last_att[1] == 21u);

    uint8_t rd_req[3] = { S5_ATT_OP_READ_REQ, 0u, 0u };
    s5_gatt_wr16(rd_req + 1u, g.char_val_handles[0]);
    lab_ble_inject_att(&g, 0x0040u, rd_req, 3u);
    assert(ctx.last_att[0] == S5_ATT_OP_READ_RSP && ctx.last_att_len == 5u);
    assert(memcmp(ctx.last_att + 1u, ctx.key4, 4u) == 0);

    uint8_t uplain[20] = { 0x10u, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15, 0xFFu, 0xFFu, 0xFFu };
    uint8_t wcmd[3u + 32u];
    wcmd[0] = S5_ATT_OP_WRITE_CMD;
    s5_gatt_wr16(wcmd + 1u, g.char_val_handles[1]);
    s5_lumix_ble_scramble(ctx.key4, uplain, wcmd + 3u, 20u);
    lab_ble_inject_att(&g, 0x0040u, wcmd, 3u + 20u);
    assert(memcmp(ctx.got_uuid, uplain + 1u, 16u) == 0);

    memset(wcmd + 3u, 0, 32u);
    strcpy((char *)(wcmd + 3u), "LUMIX LUT Creators APP 3.1.0");
    s5_gatt_wr16(wcmd + 1u, g.char_val_handles[2]);
    lab_ble_inject_att(&g, 0x0040u, wcmd, 3u + 32u);
    assert(strcmp(ctx.got_app_info, "LUMIX LUT Creators APP 3.1.0") == 0);

    uint8_t fplain[12] = { 7u, 'P','i','x','e','l',' ','8', 0u, 0xFFu, 0xFFu, 0xFFu };
    s5_gatt_wr16(wcmd + 1u, g.char_val_handles[3]);
    s5_lumix_ble_scramble(ctx.key4, fplain, wcmd + 3u, 12u);
    lab_ble_inject_att(&g, 0x0040u, wcmd, 3u + 12u);
    assert(strcmp(ctx.got_friendly, "Pixel 8") == 0 && ctx.steps_mask == 0x0F);

    uint8_t ap_up = 0x01u;
    assert(s5_gatt_notify(&g, 5u, &ap_up, 1u) == 0);
    assert(ctx.last_att[0] == S5_ATT_OP_NOTIFY && s5_gatt_rd16(ctx.last_att + 1u) == g.char_val_handles[4] && ctx.last_att[3] == 0x01u);

    /* Issue #79 regression: GATT 0x2A05 Service Changed CCCD (0x0007) read/write,
     * LE Long Term Key Request (0x3E/0x05) -> Negative Reply (0x201B), and
     * L2CAP SMP (CID 0x0006) -> Pairing Failed (0x05, 0x05). */
    uint8_t sc_rd[3] = { S5_ATT_OP_READ_REQ, 0x07u, 0x00u };
    lab_ble_inject_att(&g, 0x0040u, sc_rd, 3u);
    assert(ctx.last_att[0] == S5_ATT_OP_READ_RSP && ctx.last_att_len == 3u && ctx.last_att[1] == 0u && ctx.last_att[2] == 0u);
    uint8_t sc_wr[5] = { S5_ATT_OP_WRITE_REQ, 0x07u, 0x00u, 0x02u, 0x00u };
    lab_ble_inject_att(&g, 0x0040u, sc_wr, 5u);
    assert(ctx.last_att[0] == S5_ATT_OP_WRITE_RSP && ctx.last_att_len == 1u);

    uint8_t ev_ltk[16] = { 0x04u, 0x3Eu, 0x0Du, 0x05u, 0x40u, 0x00u };
    s5_gatt_on_hci_rx(&g, ev_ltk, sizeof(ev_ltk));
    assert(ctx.last_cmd_len == 6u && ctx.last_cmd[0] == 0x01u &&
           ctx.last_cmd[1] == 0x1Bu && ctx.last_cmd[2] == 0x20u &&
           ctx.last_cmd[4] == 0x40u && ctx.last_cmd[5] == 0x00u);

    uint8_t smp_acl[5u + 4u + 7u] = {
        0x02u, 0x40u, 0x20u, 11u, 0x00u,
        7u, 0x00u, 0x06u, 0x00u, /* L2CAP len=7, CID=0x0006 (SMP) */
        0x01u, 0x04u, 0x00u, 0x01u, 0x10u, 0x07u, 0x07u /* SMP Pairing Request */
    };
    s5_gatt_on_hci_rx(&g, smp_acl, sizeof(smp_acl));
    assert(ctx.last_l2_cid == 0x0006u && ctx.last_att_len == 2u &&
           ctx.last_att[0] == 0x05u && ctx.last_att[1] == 0x05u);

    uint8_t ev_disc[7] = { 0x04u, 0x05u, 0x04u, 0x00u, 0x40u, 0x00u, 0x13u };
    s5_gatt_on_hci_rx(&g, ev_disc, sizeof(ev_disc));
    assert(g.connected == 0u && g.conn_handle == 0xFFFFu);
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
    s5_key_test_set_screen(0x5020u, 1u, 0u, 0u, 0u, 1u, 1u); /* USB/HDMI non-busy -> OTHER, not MENU */
    assert(s5_key_get_screen_state(&st) == S5_KEY_SCOPE_OTHER && st.is_live_shooting == 0u);
    s5_key_test_set_screen(0x7000u, 1u, 0u, 0u, 0u, 1u, 1u); /* Setup menu -> MENU */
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

    /* 9. Remote physical key injection (0x9D0C PHYS_KEY SPSC queue + signed dial detents + abort) */
    uint8_t init_latched[0x58];
    memset(init_latched, 0, sizeof(init_latched));
    init_latched[0x30] = 0x53u; /* mode/drive switches must survive */
    init_latched[0x04] = 0x80u; /* stale b0 trig edge must be scrubbed */
    s5_key_test_remote_reset(init_latched);
    assert(s5_key_remote_press(3u, 0x10u, 0u) == S5_ERR_INVAL);
    assert(s5_key_remote_press(0u, 0u, 0u) == S5_ERR_INVAL);
    assert(s5_key_remote_pending() == 0u);
    /* Fill 16-slot SPSC ring -> 17th must return S5_ERR_BUSY */
    for (uint32_t i = 0u; i < S5_KEY_REMOTE_QUEUE; ++i)
        assert(s5_key_remote_press(S5_KEY_BANK_B0, 0x10u, 1u) == S5_OK);
    assert(s5_key_remote_pending() == S5_KEY_REMOTE_QUEUE);
    assert(s5_key_remote_press(S5_KEY_BANK_B0, 0x10u, 1u) == S5_ERR_BUSY);
    /* Abort before any tick clears all 16 queued items cleanly */
    s5_key_remote_abort();
    s5_key_remote_tick(10u);
    assert(s5_key_remote_pending() == 0u);
    /* Verify MENU/SET hold_ms=60 + signed dial deltas (fdial_r=+1, fdial_l=-1, cdial_l=-1, rdial_r=+1) */
    assert(s5_key_remote_press(S5_KEY_BANK_B0, 0x00000010u, 60u) == S5_OK);
    assert(s5_key_remote_press(S5_KEY_BANK_B1, 0x00000002u, 0u) == S5_OK); /* fdial_r */
    assert(s5_key_remote_press(S5_KEY_BANK_B1, 0x00000001u, 0u) == S5_OK); /* fdial_l */
    assert(s5_key_remote_press(S5_KEY_BANK_B0, 0x04000000u, 0u) == S5_OK); /* cdial_l */
    assert(s5_key_remote_press(S5_KEY_BANK_B1, 0x00000008u, 0u) == S5_OK); /* rdial_r */
    uint32_t rnow = 100u;
    for (int i = 0; i < 40; ++i) {
        s5_key_remote_tick(rnow);
        rnow += 20u;
    }
    assert(s5_key_remote_pending() == 0u);
    uint8_t rpkts[32][0x58];
    uint32_t rcnt = s5_key_test_remote_get(rpkts, 32u);
    assert(rcnt == 12u); /* 4 MENU (0/20/40/60ms) + 2*4 dials */
    for (uint32_t i = 0u; i < rcnt; ++i) {
        assert(rpkts[i][0x30] == 0x53u);
        assert((rpkts[i][0x04] & 0x80u) == 0u);
    }
    assert((int8_t)rpkts[4][0x41] == 1);   /* fdial_r = +1 */
    assert((int8_t)rpkts[6][0x41] == -1);  /* fdial_l = -1 */
    assert((int8_t)rpkts[8][0x3F] == -1);  /* cdial_l = -1 */
    assert((int8_t)rpkts[10][0x42] == 1);  /* rdial_r = +1 */
    /* Real-hardware 30 ms uiTSK cadence: hold_ms=1200 must release right at ~1200 ms (NOT 1800 ms!) */
    s5_key_test_remote_reset(init_latched);
    assert(s5_key_remote_press(S5_KEY_BANK_B0, 0x00000400u, 1200u) == S5_OK);
    uint32_t t_start = rnow;
    while (s5_key_remote_pending() != 0u) {
        s5_key_remote_tick(rnow);
        rnow += 30u;
    }
    uint32_t dt_real = rnow - t_start;
    assert(dt_real >= 1200u && dt_real <= 1350u);
    /* Mid-hold abort must emit a clean release packet instead of leaving held bit stuck */
    s5_key_test_remote_reset(init_latched);
    assert(s5_key_remote_press(S5_KEY_BANK_B0, 0x00000300u, 5000u) == S5_OK);
    assert(s5_key_remote_press(S5_KEY_BANK_B0, 0x00000010u, 40u) == S5_OK);
    s5_key_remote_tick(rnow); rnow += 20u; /* trig+held for shutter */
    s5_key_remote_abort();
    s5_key_remote_tick(rnow); rnow += 20u; /* immediate rel for shutter; queued menu dropped */
    for (int i = 0; i < 6; ++i) { s5_key_remote_tick(rnow); rnow += 20u; }
    assert(s5_key_remote_pending() == 0u);
    rcnt = s5_key_test_remote_get(rpkts, 32u);
    assert(rcnt == 2u);
    uint32_t rel_held = 0u, rel_edge = 0u;
    memcpy(&rel_held, &rpkts[1][0], 4u);
    memcpy(&rel_edge, &rpkts[1][12], 4u);
    assert((rel_held & 0x300u) == 0u && (rel_edge & 0x300u) == 0x300u);

    s5_key_shutdown();
    assert(s5_key_has_active_hooks() == 0);
    assert(s5_key_remote_pending() == 0u);
}

/* ==================== LUMIX Lab TLS Resumption & Gallery Tests ==================== */

typedef struct {
    uint8_t  tx[4096];
    uint32_t tx_len;
    uint8_t  app_rx[512];
    uint32_t app_rx_len;
} MockLabTlsPipe;

static int mock_lab_tls_raw_tx(void *ctx, int32_t conn_id, const void *data, uint32_t len) {
    (void)conn_id;
    MockLabTlsPipe *p = (MockLabTlsPipe *)ctx;
    assert(p->tx_len + len <= sizeof(p->tx));
    memcpy(p->tx + p->tx_len, data, len);
    p->tx_len += len;
    return (int)len;
}

static void mock_lab_tls_app_rx(void *ctx, int32_t slot, const uint8_t *pt, uint32_t len) {
    (void)slot;
    MockLabTlsPipe *p = (MockLabTlsPipe *)ctx;
    assert(p->app_rx_len + len <= sizeof(p->app_rx));
    memcpy(p->app_rx + p->app_rx_len, pt, len);
    p->app_rx_len += len;
}

static uint32_t build_mock_client_hello_ex(uint8_t *rec, const uint8_t cli_rand[32],
                                           const uint8_t *sid, uint8_t sid_len, int with_ems) {
    uint32_t pos = 5u;
    uint32_t ext_len = 5u + (with_ems ? 4u : 0u);
    uint32_t body_len = 2u + 32u + 1u + sid_len + 2u + 4u + 2u + 2u + ext_len;
    rec[pos++] = 0x01u; /* ClientHello */
    ltls_wr24be(rec + pos, body_len); pos += 3u;
    rec[pos++] = 0x03u; rec[pos++] = 0x03u; /* TLS 1.2 */
    memcpy(rec + pos, cli_rand, 32u); pos += 32u;
    rec[pos++] = sid_len;
    if (sid_len > 0u) { memcpy(rec + pos, sid, sid_len); pos += sid_len; }
    ltls_wr16be(rec + pos, 4u); pos += 2u;
    ltls_wr16be(rec + pos, 0xCCA9u); pos += 2u; /* ECDHE_ECDSA_CHACHA20_POLY1305 */
    ltls_wr16be(rec + pos, 0x00FFu); pos += 2u; /* SCSV */
    rec[pos++] = 1u; rec[pos++] = 0u; /* compression: null */
    ltls_wr16be(rec + pos, (uint16_t)ext_len); pos += 2u;
    ltls_wr16be(rec + pos, 0xFF01u); pos += 2u;
    ltls_wr16be(rec + pos, 1u); pos += 2u;
    rec[pos++] = 0u;
    if (with_ems) {
        ltls_wr16be(rec + pos, 0x0017u); pos += 2u; /* RFC 7627 Extended Master Secret */
        ltls_wr16be(rec + pos, 0u); pos += 2u;
    }

    rec[0] = LAB_TLS_REC_HS;
    rec[1] = 0x03u; rec[2] = 0x03u;
    ltls_wr16be(rec + 3u, (uint16_t)(pos - 5u));
    return pos;
}

static uint32_t build_mock_client_hello(uint8_t *rec, const uint8_t cli_rand[32],
                                        const uint8_t *sid, uint8_t sid_len) {
    return build_mock_client_hello_ex(rec, cli_rand, sid, sid_len, 0);
}

static int host_p256_parse_der_int(const uint8_t *buf, uint32_t len, uint32_t out[8]) {
    if (len == 0u || len > 33u) return -1;
    if (len == 33u) {
        if (buf[0] != 0x00u || (buf[1] & 0x80u) == 0u) return -1;
        buf++; len--;
    } else if (buf[0] == 0x00u && len > 1u && (buf[1] & 0x80u) == 0u) {
        return -1;
    }
    uint8_t be[32];
    memset(be, 0, sizeof(be));
    memcpy(be + (32u - len), buf, len);
    for (uint32_t i = 0u; i < 8u; ++i) out[i] = ltls_rd32be(be + (7u - i) * 4u);
    return 0;
}

static void host_p256_verify_der(const uint8_t digest[32], const uint8_t *der, uint32_t der_len) {
    assert(der_len >= 8u && der_len <= 72u);
    assert(der[0] == 0x30u && (uint32_t)der[1] + 2u == der_len);
    assert(der[2] == 0x02u);
    uint32_t rlen = der[3];
    assert(rlen >= 1u && rlen <= 33u && 4u + rlen + 2u <= der_len && der[4u + rlen] == 0x02u);
    uint32_t slen = der[5u + rlen];
    assert(slen >= 1u && slen <= 33u && 6u + rlen + slen == der_len);

    uint32_t r[8], s[8], z[8], one[8];
    assert(host_p256_parse_der_int(der + 4u, rlen, r) == 0);
    assert(host_p256_parse_der_int(der + 6u + rlen, slen, s) == 0);
    assert(!p256_is_zero(r) && !p256_ge(r, k_p256_n));
    assert(!p256_is_zero(s) && !p256_ge(s, k_p256_n));
    /* Low-S canonical check: s <= n/2 */
    assert(p256_ge(k_p256_n_half, s));

    memset(one, 0, sizeof(one));
    one[0] = 1u;
    for (uint32_t i = 0u; i < 8u; ++i) z[i] = ltls_rd32be(digest + (7u - i) * 4u);
    if (p256_ge(z, k_p256_n)) (void)p256_raw_sub(z, z, k_p256_n);

    /* w = s^-1 mod n; u1 = z*w mod n; u2 = r*w mod n */
    uint32_t sm[8], w[8], zm[8], rm[8], u1[8], u2[8], t[8];
    p256_mont_mul(sm, s, k_p256_n_r2, k_p256_n, LAB_P256_N_N0);
    p256_mont_pow(w, sm, k_p256_n_m2, k_p256_n, k_p256_n_r, LAB_P256_N_N0);
    p256_mont_mul(zm, z, k_p256_n_r2, k_p256_n, LAB_P256_N_N0);
    p256_mont_mul(rm, r, k_p256_n_r2, k_p256_n, LAB_P256_N_N0);
    p256_mont_mul(t, zm, w, k_p256_n, LAB_P256_N_N0);
    p256_mont_mul(u1, t, one, k_p256_n, LAB_P256_N_N0);
    p256_mont_mul(t, rm, w, k_p256_n, LAB_P256_N_N0);
    p256_mont_mul(u2, t, one, k_p256_n, LAB_P256_N_N0);

    /* R = u1*G + u2*Q in Jacobian Montgomery coordinates */
    uint32_t qxm[8], qym[8], X[8], Y[8], Z[8];
    p256_mont_mul(qxm, k_lab_tls_ec_qx, k_p256_p_r2, k_p256_p, LAB_P256_P_N0);
    p256_mont_mul(qym, k_lab_tls_ec_qy, k_p256_p_r2, k_p256_p, LAB_P256_P_N0);
    memset(X, 0, sizeof(X)); memset(Y, 0, sizeof(Y)); memset(Z, 0, sizeof(Z));
    for (int bit = 255; bit >= 0; --bit) {
        p256_jac_dbl(X, Y, Z);
        if ((u1[bit >> 5] >> (bit & 31)) & 1u)
            p256_jac_madd(X, Y, Z, k_lab_p256_g_mont[0][0], k_lab_p256_g_mont[0][1]);
        if ((u2[bit >> 5] >> (bit & 31)) & 1u)
            p256_jac_madd(X, Y, Z, qxm, qym);
    }
    assert(!p256_is_zero(Z));
    uint32_t zinv[8], zinv2[8], xm[8], x[8];
    p256_mont_pow(zinv, Z, k_p256_p_m2, k_p256_p, k_p256_p_r, LAB_P256_P_N0);
    p256_mont_mul(zinv2, zinv, zinv, k_p256_p, LAB_P256_P_N0);
    p256_mont_mul(xm, X, zinv2, k_p256_p, LAB_P256_P_N0);
    p256_mont_mul(x, xm, one, k_p256_p, LAB_P256_P_N0);
    if (p256_ge(x, k_p256_n)) (void)p256_raw_sub(x, x, k_p256_n);
    assert(memcmp(x, r, sizeof(x)) == 0);
}

static void client_encrypt_rec(const uint8_t key[32], const uint8_t iv[12], uint64_t *seq,
                               uint8_t rtype, const uint8_t *pt, uint32_t pt_len, uint8_t *out) {
    uint8_t nonce[12], aad[13];
    ltls_make_nonce(iv, *seq, nonce);
    ltls_wr64be(aad, *seq);
    aad[8] = rtype; aad[9] = 0x03u; aad[10] = 0x03u;
    ltls_wr16be(aad + 11u, (uint16_t)pt_len);
    out[0] = rtype; out[1] = 0x03u; out[2] = 0x03u;
    ltls_wr16be(out + 3u, (uint16_t)(pt_len + 16u));
    ltls_chacha20_xor(key, 1u, nonce, pt, out + 5u, pt_len);
    ltls_aead_tag(key, nonce, aad, out + 5u, pt_len, out + 5u + pt_len);
    (*seq)++;
}

static void client_decrypt_rec(const uint8_t key[32], const uint8_t iv[12], uint64_t *seq,
                               const uint8_t *rec, uint32_t rec_len, uint8_t *pt_out, uint32_t *pt_len) {
    assert(rec_len >= 21u);
    uint8_t rtype = rec[0];
    uint32_t body_len = ltls_rd16be(rec + 3u);
    assert(5u + body_len == rec_len && body_len >= 16u);
    uint32_t plen = body_len - 16u;
    uint8_t nonce[12], aad[13], tag[16];
    ltls_make_nonce(iv, *seq, nonce);
    ltls_wr64be(aad, *seq);
    aad[8] = rtype; aad[9] = 0x03u; aad[10] = 0x03u;
    ltls_wr16be(aad + 11u, (uint16_t)plen);
    ltls_aead_tag(key, nonce, aad, rec + 5u, plen, tag);
    assert(memcmp(tag, rec + 5u + plen, 16u) == 0);
    ltls_chacha20_xor(key, 1u, nonce, rec + 5u, pt_out, plen);
    (*seq)++;
    *pt_len = plen;
}

static void test_lab_tls_resumption(void) {
    lab_tls_sess_cache_clear();

    /* 1. Verify ECDSA P-256 scalar mul (d*G == Qx) & DER signature structure */
    uint32_t chk_qx[8];
    assert(p256_scalar_mul_g_x(chk_qx, k_lab_tls_ec_d) == 0);
    assert(memcmp(chk_qx, k_lab_tls_ec_qx, sizeof(chk_qx)) == 0);

    uint8_t test_dig[32], test_seed[32], test_sig[72];
    for (uint32_t i = 0u; i < 32u; ++i) {
        test_dig[i]  = (uint8_t)(0xA0u + i);
        test_seed[i] = (uint8_t)(0x55u ^ i);
    }
    uint32_t test_sig_len = ltls_ecdsa_p256_sign_sha256(test_dig, test_seed, test_sig);
    host_p256_verify_der(test_dig, test_sig, test_sig_len);

    /* 2. Full TLS 1.2 handshake -> caches 32B session_id -> exchanges encrypted app data */
    LabTlsConn c1;
    MockLabTlsPipe p1;
    memset(&p1, 0, sizeof(p1));
    lab_tls_conn_reset(&c1, 1);

    uint8_t cli_rand1[32], ch1[128];
    for (uint32_t i = 0u; i < 32u; ++i) cli_rand1[i] = (uint8_t)(0x11u + i);
    uint32_t ch1_len = build_mock_client_hello(ch1, cli_rand1, NULL, 0u);

    LabSha256 hs1;
    ltls_sha256_init(&hs1);
    ltls_sha256_update(&hs1, ch1 + 5u, ch1_len - 5u);

    assert(lab_tls_on_rx(&c1, 0, ch1, ch1_len, 0x101u, mock_lab_tls_raw_tx, &p1, mock_lab_tls_app_rx, &p1) == 0);
    assert(c1.state == LAB_TLS_ST_WAIT_CKE && c1.resumed == 0u);
    assert(p1.tx_len > 500u && p1.tx[0] == LAB_TLS_REC_HS);

    uint32_t srv_flight_len = ltls_rd16be(p1.tx + 3u);
    assert(5u + srv_flight_len == p1.tx_len);
    ltls_sha256_update(&hs1, p1.tx + 5u, srv_flight_len);

    /* Parse ServerHello -> extract srv_rand1, sid1, and walk to ServerKeyExchange for srv_pub */
    const uint8_t *sp = p1.tx + 5u;
    assert(sp[0] == 0x02u);
    uint32_t sh_len = ltls_rd24be(sp + 1u);
    uint8_t srv_rand1[32], sid1[LAB_TLS_SID_LEN];
    memcpy(srv_rand1, sp + 6u, 32u);
    assert(sp[38] == LAB_TLS_SID_LEN);
    memcpy(sid1, sp + 39u, LAB_TLS_SID_LEN);
    sp += 4u + sh_len;
    assert(sp[0] == 0x0Bu); /* Certificate */
    sp += 4u + ltls_rd24be(sp + 1u);
    assert(sp[0] == 0x0Cu); /* ServerKeyExchange */
    assert(sp[4] == 0x03u && sp[5] == 0x00u && sp[6] == 0x1Du && sp[7] == 32u);
    uint8_t srv_pub[32];
    memcpy(srv_pub, sp + 8u, 32u);
    assert(sp[40] == 0x04u && sp[41] == 0x03u); /* ecdsa_secp256r1_sha256 */
    uint32_t ske_sig_len = ltls_rd16be(sp + 42u);
    {
        LabSha256 skeh;
        uint8_t ske_dig[32];
        ltls_sha256_init(&skeh);
        ltls_sha256_update(&skeh, cli_rand1, 32u);
        ltls_sha256_update(&skeh, srv_rand1, 32u);
        ltls_sha256_update(&skeh, sp + 4u, 36u);
        ltls_sha256_final(&skeh, ske_dig);
        host_p256_verify_der(ske_dig, sp + 44u, ske_sig_len);
    }

    /* Client X25519 + master_secret + keys */
    static const uint8_t k_x25519_base[32] = { 9u };
    uint8_t cli_priv[32], cli_pub[32], pms[32], ms1[48];
    for (uint32_t i = 0u; i < 32u; ++i) cli_priv[i] = (uint8_t)(0x42u + i);
    ltls_x25519(cli_pub, cli_priv, k_x25519_base);
    ltls_x25519(pms, cli_priv, srv_pub);

    uint8_t seed[64], kb[88];
    memcpy(seed, cli_rand1, 32u); memcpy(seed + 32u, srv_rand1, 32u);
    ltls_prf_sha256(pms, 32u, "master secret", seed, 64u, ms1, 48u);
    memcpy(seed, srv_rand1, 32u); memcpy(seed + 32u, cli_rand1, 32u);
    ltls_prf_sha256(ms1, 48u, "key expansion", seed, 64u, kb, 88u);
    uint8_t *ck1 = kb, *sk1 = kb + 32u, *civ1 = kb + 64u, *siv1 = kb + 76u;
    uint64_t cseq1 = 0u, sseq1 = 0u;

    /* Send CKE + CCS + ClientFinished */
    uint8_t cke[42];
    cke[0] = LAB_TLS_REC_HS; cke[1] = 0x03u; cke[2] = 0x03u; ltls_wr16be(cke + 3u, 37u);
    cke[5] = 0x10u; ltls_wr24be(cke + 6u, 33u); cke[9] = 32u;
    memcpy(cke + 10u, cli_pub, 32u);
    ltls_sha256_update(&hs1, cke + 5u, 37u);

    uint8_t dig1[32], cfin1[16], cfin1_rec[37];
    ltls_sha256_final(&hs1, dig1);
    cfin1[0] = 0x14u; ltls_wr24be(cfin1 + 1u, 12u);
    ltls_prf_sha256(ms1, 48u, "client finished", dig1, 32u, cfin1 + 4u, 12u);
    ltls_sha256_update(&hs1, cfin1, 16u);
    client_encrypt_rec(ck1, civ1, &cseq1, LAB_TLS_REC_HS, cfin1, 16u, cfin1_rec);

    uint8_t ccs[6] = { LAB_TLS_REC_CCS, 0x03u, 0x03u, 0x00u, 0x01u, 0x01u };
    p1.tx_len = 0u;
    assert(lab_tls_on_rx(&c1, 0, cke, sizeof(cke), 0u, mock_lab_tls_raw_tx, &p1, mock_lab_tls_app_rx, &p1) == 0);
    assert(lab_tls_on_rx(&c1, 0, ccs, sizeof(ccs), 0u, mock_lab_tls_raw_tx, &p1, mock_lab_tls_app_rx, &p1) == 0);
    assert(lab_tls_on_rx(&c1, 0, cfin1_rec, sizeof(cfin1_rec), 0u, mock_lab_tls_raw_tx, &p1, mock_lab_tls_app_rx, &p1) == 0);
    assert(c1.state == LAB_TLS_ST_APP && p1.tx_len == 43u && p1.tx[0] == LAB_TLS_REC_CCS);

    uint8_t dec_sfin[32], exp_sfin[12];
    uint32_t dec_len = 0u;
    client_decrypt_rec(sk1, siv1, &sseq1, p1.tx + 6u, 37u, dec_sfin, &dec_len);
    ltls_sha256_final(&hs1, dig1);
    ltls_prf_sha256(ms1, 48u, "server finished", dig1, 32u, exp_sfin, 12u);
    assert(dec_len == 16u && dec_sfin[0] == 0x14u && memcmp(dec_sfin + 4u, exp_sfin, 12u) == 0);

    /* 3. Abbreviated TLS 1.2 Session ID Resumption on fresh connection c2 (zero RSA/X25519!) */
    LabTlsConn c2;
    MockLabTlsPipe p2;
    memset(&p2, 0, sizeof(p2));
    lab_tls_conn_reset(&c2, 2);

    uint8_t cli_rand2[32], ch2[128];
    for (uint32_t i = 0u; i < 32u; ++i) cli_rand2[i] = (uint8_t)(0x77u + i);
    uint32_t ch2_len = build_mock_client_hello(ch2, cli_rand2, sid1, LAB_TLS_SID_LEN);

    LabSha256 hs2;
    ltls_sha256_init(&hs2);
    ltls_sha256_update(&hs2, ch2 + 5u, ch2_len - 5u);

    assert(lab_tls_on_rx(&c2, 1, ch2, ch2_len, 0x202u, mock_lab_tls_raw_tx, &p2, mock_lab_tls_app_rx, &p2) == 0);
    assert(c2.state == LAB_TLS_ST_WAIT_CCS && c2.resumed == 1u);
    assert(p2.tx_len < 200u && p2.tx[0] == LAB_TLS_REC_HS);

    /* Parse resumed ServerHello + CCS + encrypted ServerFinished */
    uint32_t rsh_rec_len = ltls_rd16be(p2.tx + 3u);
    uint8_t srv_rand2[32];
    assert(p2.tx[5] == 0x02u && p2.tx[5u + 38u] == LAB_TLS_SID_LEN);
    assert(memcmp(p2.tx + 5u + 39u, sid1, LAB_TLS_SID_LEN) == 0);
    memcpy(srv_rand2, p2.tx + 5u + 6u, 32u);
    ltls_sha256_update(&hs2, p2.tx + 5u, rsh_rec_len);

    uint32_t ccs_off = 5u + rsh_rec_len;
    assert(p2.tx[ccs_off] == LAB_TLS_REC_CCS && ccs_off + 6u + 37u == p2.tx_len);

    /* Derive resumed keys from cached ms1 + fresh randoms */
    uint8_t kb2[88];
    memcpy(seed, srv_rand2, 32u); memcpy(seed + 32u, cli_rand2, 32u);
    ltls_prf_sha256(ms1, 48u, "key expansion", seed, 64u, kb2, 88u);
    uint8_t *ck2 = kb2, *sk2 = kb2 + 32u, *civ2 = kb2 + 64u, *siv2 = kb2 + 76u;
    uint64_t cseq2 = 0u, sseq2 = 0u;

    client_decrypt_rec(sk2, siv2, &sseq2, p2.tx + ccs_off + 6u, 37u, dec_sfin, &dec_len);
    uint8_t dig2[32];
    ltls_sha256_final(&hs2, dig2);
    ltls_prf_sha256(ms1, 48u, "server finished", dig2, 32u, exp_sfin, 12u);
    assert(dec_len == 16u && dec_sfin[0] == 0x14u && memcmp(dec_sfin + 4u, exp_sfin, 12u) == 0);
    ltls_sha256_update(&hs2, dec_sfin, 16u);

    /* Send Client CCS + ClientFinished -> server enters APP state */
    uint8_t cfin2[16], cfin2_rec[37];
    ltls_sha256_final(&hs2, dig2);
    cfin2[0] = 0x14u; ltls_wr24be(cfin2 + 1u, 12u);
    ltls_prf_sha256(ms1, 48u, "client finished", dig2, 32u, cfin2 + 4u, 12u);
    client_encrypt_rec(ck2, civ2, &cseq2, LAB_TLS_REC_HS, cfin2, 16u, cfin2_rec);

    p2.tx_len = 0u;
    assert(lab_tls_on_rx(&c2, 1, ccs, sizeof(ccs), 0u, mock_lab_tls_raw_tx, &p2, mock_lab_tls_app_rx, &p2) == 0);
    assert(lab_tls_on_rx(&c2, 1, cfin2_rec, sizeof(cfin2_rec), 0u, mock_lab_tls_raw_tx, &p2, mock_lab_tls_app_rx, &p2) == 0);
    assert(c2.state == LAB_TLS_ST_APP && p2.tx_len == 0u);

    /* Exchange encrypted HTTP payload over resumed session */
    const char *req_s = "POST /media/gallery/thumbnail";
    uint8_t app_rec[128];
    client_encrypt_rec(ck2, civ2, &cseq2, LAB_TLS_REC_APP, (const uint8_t *)req_s, (uint32_t)strlen(req_s), app_rec);
    assert(lab_tls_on_rx(&c2, 1, app_rec, 5u + (uint32_t)strlen(req_s) + 16u, 0u,
                         mock_lab_tls_raw_tx, &p2, mock_lab_tls_app_rx, &p2) == 0);
    assert(p2.app_rx_len == strlen(req_s) && memcmp(p2.app_rx, req_s, p2.app_rx_len) == 0);

    const char *rsp_s = "HTTP/1.1 200 OK\r\n";
    assert(lab_tls_send_enc(&c2, LAB_TLS_REC_APP, (const uint8_t *)rsp_s, (uint32_t)strlen(rsp_s), mock_lab_tls_raw_tx, &p2) == 0);
    uint8_t dec_app[64];
    client_decrypt_rec(sk2, siv2, &sseq2, p2.tx, p2.tx_len, dec_app, &dec_len);
    assert(dec_len == strlen(rsp_s) && memcmp(dec_app, rsp_s, dec_len) == 0);

    /* Verify clean close_notify returns +1 (not fatal -1) */
    uint8_t cn_pt[2] = { 1u, 0u }; /* warning, close_notify */
    uint8_t cn_rec[32];
    client_encrypt_rec(ck2, civ2, &cseq2, LAB_TLS_REC_ALERT, cn_pt, 2u, cn_rec);
    assert(lab_tls_on_rx(&c2, 1, cn_rec, 5u + 2u + 16u, 0u,
                         mock_lab_tls_raw_tx, &p2, mock_lab_tls_app_rx, &p2) == 1);
    assert(c2.state == LAB_TLS_ST_CLOSED);

    /* 4. Unknown SID falls back cleanly to full handshake */
    LabTlsConn c3;
    MockLabTlsPipe p3;
    memset(&p3, 0, sizeof(p3));
    lab_tls_conn_reset(&c3, 3);
    uint8_t bad_sid[LAB_TLS_SID_LEN];
    memset(bad_sid, 0xEE, sizeof(bad_sid));
    uint32_t ch3_len = build_mock_client_hello(ch2, cli_rand2, bad_sid, LAB_TLS_SID_LEN);
    assert(lab_tls_on_rx(&c3, 2, ch2, ch3_len, 0x303u, mock_lab_tls_raw_tx, &p3, mock_lab_tls_app_rx, &p3) == 0);
    assert(c3.state == LAB_TLS_ST_WAIT_CKE && c3.resumed == 0u && p3.tx_len > 500u);

    /* 5. RFC 7627 Extended Master Secret (0x0017): full handshake, EMS resumption, and EMS-mismatch rejection */
    LabTlsConn ce1;
    MockLabTlsPipe pe1;
    memset(&pe1, 0, sizeof(pe1));
    lab_tls_conn_reset(&ce1, 4);
    uint8_t erand1[32], ech1[128];
    for (uint32_t i = 0u; i < 32u; ++i) erand1[i] = (uint8_t)(0x91u + i);
    uint32_t ech1_len = build_mock_client_hello_ex(ech1, erand1, NULL, 0u, 1);
    LabSha256 hse;
    ltls_sha256_init(&hse);
    ltls_sha256_update(&hse, ech1 + 5u, ech1_len - 5u);
    assert(lab_tls_on_rx(&ce1, 0, ech1, ech1_len, 0x404u, mock_lab_tls_raw_tx, &pe1, mock_lab_tls_app_rx, &pe1) == 0);
    assert(ce1.state == LAB_TLS_ST_WAIT_CKE && ce1.has_ems == 1u);
    uint32_t ef_len = ltls_rd16be(pe1.tx + 3u);
    ltls_sha256_update(&hse, pe1.tx + 5u, ef_len);
    const uint8_t *ep = pe1.tx + 5u;
    uint8_t esrv_rand[32], esid[LAB_TLS_SID_LEN], esrv_pub[32];
    memcpy(esrv_rand, ep + 6u, 32u);
    memcpy(esid, ep + 39u, LAB_TLS_SID_LEN);
    ep += 4u + ltls_rd24be(ep + 1u);
    ep += 4u + ltls_rd24be(ep + 1u);
    memcpy(esrv_pub, ep + 8u, 32u);
    uint8_t epms[32], ems[48], ekb[88];
    ltls_x25519(epms, cli_priv, esrv_pub);
    ltls_sha256_update(&hse, cke + 5u, 37u);
    LabSha256 hse_snap = hse;
    uint8_t esess_hash[32];
    ltls_sha256_final(&hse_snap, esess_hash);
    ltls_prf_sha256(epms, 32u, "extended master secret", esess_hash, 32u, ems, 48u);
    memcpy(seed, esrv_rand, 32u); memcpy(seed + 32u, erand1, 32u);
    ltls_prf_sha256(ems, 48u, "key expansion", seed, 64u, ekb, 88u);
    uint64_t ecseq = 0u;
    uint8_t ecfin[16], ecfin_rec[37];
    ecfin[0] = 0x14u; ltls_wr24be(ecfin + 1u, 12u);
    ltls_prf_sha256(ems, 48u, "client finished", esess_hash, 32u, ecfin + 4u, 12u);
    client_encrypt_rec(ekb, ekb + 64u, &ecseq, LAB_TLS_REC_HS, ecfin, 16u, ecfin_rec);
    pe1.tx_len = 0u;
    assert(lab_tls_on_rx(&ce1, 0, cke, sizeof(cke), 0u, mock_lab_tls_raw_tx, &pe1, mock_lab_tls_app_rx, &pe1) == 0);
    assert(lab_tls_on_rx(&ce1, 0, ccs, sizeof(ccs), 0u, mock_lab_tls_raw_tx, &pe1, mock_lab_tls_app_rx, &pe1) == 0);
    assert(lab_tls_on_rx(&ce1, 0, ecfin_rec, sizeof(ecfin_rec), 0u, mock_lab_tls_raw_tx, &pe1, mock_lab_tls_app_rx, &pe1) == 0);
    assert(ce1.state == LAB_TLS_ST_APP);

    /* EMS session resumes with EMS=1, MUST NOT resume with EMS=0 */
    LabTlsConn ce2;
    MockLabTlsPipe pe2;
    memset(&pe2, 0, sizeof(pe2));
    lab_tls_conn_reset(&ce2, 5);
    uint32_t ech_noems = build_mock_client_hello_ex(ech1, cli_rand2, esid, LAB_TLS_SID_LEN, 0);
    assert(lab_tls_on_rx(&ce2, 0, ech1, ech_noems, 0x505u, mock_lab_tls_raw_tx, &pe2, mock_lab_tls_app_rx, &pe2) == 0);
    assert(ce2.resumed == 0u && ce2.state == LAB_TLS_ST_WAIT_CKE);

    memset(&pe2, 0, sizeof(pe2));
    lab_tls_conn_reset(&ce2, 6);
    uint32_t ech_ems = build_mock_client_hello_ex(ech1, cli_rand2, esid, LAB_TLS_SID_LEN, 1);
    assert(lab_tls_on_rx(&ce2, 0, ech1, ech_ems, 0x606u, mock_lab_tls_raw_tx, &pe2, mock_lab_tls_app_rx, &pe2) == 0);
    assert(ce2.resumed == 1u && ce2.has_ems == 1u && ce2.state == LAB_TLS_ST_WAIT_CCS);
}

typedef struct {
    const char *path;
    const uint8_t *data;
    uint32_t len;
} MockGalFile;

static MockGalFile g_mgal_files[2];
static uint32_t    g_mgal_pos[2];

static int mgal_dir_list(const char *path, s5_dir_cb cb, void *ctx) {
    S5DirEntry e;
    memset(&e, 0, sizeof(e));
    if (strcmp(path, "A:\\DCIM") == 0) {
        strcpy(e.name, "100_PANA");
        e.attr = S5_DIR_ATTR_DIR;
        cb(&e, ctx);
        return 1;
    }
    if (strcmp(path, "A:\\DCIM\\100_PANA") == 0) {
        strcpy(e.name, "P1000001.JPG");
        e.size = g_mgal_files[0].len;
        e.year = 2026u; e.month = 12u; e.day = 5u; e.hour = 10u; e.minute = 0u; e.second = 1u;
        cb(&e, ctx);
        strcpy(e.name, "P1000002.MP4");
        e.size = g_mgal_files[1].len;
        e.year = 2026u; e.month = 12u; e.day = 5u; e.hour = 10u; e.minute = 0u; e.second = 2u;
        cb(&e, ctx);
        return 2;
    }
    return 0;
}

static int mgal_file_open(const char *path, uint32_t mode, uint32_t *out_fd) {
    (void)mode;
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (strcmp(path, g_mgal_files[i].path) == 0) {
            g_mgal_pos[i] = 0u;
            *out_fd = i + 1u;
            return 0;
        }
    }
    return -1;
}

static uint32_t mgal_file_read(uint32_t fd, void *buf, uint32_t size) {
    if (fd < 1u || fd > 2u) return 0u;
    uint32_t idx = fd - 1u;
    uint32_t rem = (g_mgal_pos[idx] < g_mgal_files[idx].len) ? (g_mgal_files[idx].len - g_mgal_pos[idx]) : 0u;
    uint32_t n = (size < rem) ? size : rem;
    if (n > 0u) {
        memcpy(buf, g_mgal_files[idx].data + g_mgal_pos[idx], n);
        g_mgal_pos[idx] += n;
    }
    return n;
}

static int mgal_file_seek(uint32_t fd, int32_t offset, uint32_t origin) {
    if (fd < 1u || fd > 2u || origin != S5_SEEK_SET || offset < 0) return -1;
    uint32_t idx = fd - 1u;
    if ((uint32_t)offset > g_mgal_files[idx].len) return -1;
    g_mgal_pos[idx] = (uint32_t)offset;
    return 0;
}

static void mgal_file_close(uint32_t fd) { (void)fd; }

static uint32_t make_synthetic_thumb_jpeg(uint8_t *dst, uint8_t fill_byte) {
    /* Minimal valid SOI + APP0 + SOS + 64B entropy + EOI = 80 bytes */
    uint32_t p = 0u;
    dst[p++] = 0xFFu; dst[p++] = 0xD8u;
    dst[p++] = 0xFFu; dst[p++] = 0xE0u; dst[p++] = 0x00u; dst[p++] = 0x04u; dst[p++] = 'J'; dst[p++] = 'F';
    dst[p++] = 0xFFu; dst[p++] = 0xDAu; dst[p++] = 0x00u; dst[p++] = 0x04u; dst[p++] = 0x01u; dst[p++] = 0x00u;
    for (uint32_t i = 0u; i < 64u; ++i) dst[p++] = fill_byte;
    dst[p++] = 0xFFu; dst[p++] = 0xD9u;
    return p;
}

static void test_lab_gallery_video_and_thumb(void) {
    /* 1. Synthetic P1000001.JPG with APP1 EXIF IFD1 pointing to offset 20480 (beyond 16 KiB fast header!) */
    static uint8_t jpg_buf[24576];
    memset(jpg_buf, 0, sizeof(jpg_buf));
    uint8_t jpg_th[96];
    uint32_t jpg_th_len = make_synthetic_thumb_jpeg(jpg_th, 0x33u);
    const uint32_t thumb_file_off = 20480u;
    jpg_buf[0] = 0xFFu; jpg_buf[1] = 0xD8u;
    jpg_buf[2] = 0xFFu; jpg_buf[3] = 0xE1u;
    jpg_buf[4] = 0x60u; jpg_buf[5] = 0x00u; /* APP1 seglen > 16 KiB (simulates large MakerNote) */
    memcpy(jpg_buf + 6u, "Exif\0\0", 6u);
    const uint32_t tiff = 12u;
    jpg_buf[tiff + 0u] = 'I'; jpg_buf[tiff + 1u] = 'I';
    s5_wr_u16le(jpg_buf + tiff + 2u, 42u);
    s5_wr_u32le(jpg_buf + tiff + 4u, 8u);   /* IFD0 at tiff+8 */
    s5_wr_u16le(jpg_buf + tiff + 8u, 0u);   /* 0 IFD0 entries */
    s5_wr_u32le(jpg_buf + tiff + 10u, 20u); /* IFD1 at tiff+20 */
    s5_wr_u16le(jpg_buf + tiff + 20u, 2u);  /* 2 IFD1 entries: 0x0201 + 0x0202 */
    s5_wr_u16le(jpg_buf + tiff + 22u, 0x0201u);
    s5_wr_u32le(jpg_buf + tiff + 30u, thumb_file_off - tiff);
    s5_wr_u16le(jpg_buf + tiff + 34u, 0x0202u);
    s5_wr_u32le(jpg_buf + tiff + 42u, jpg_th_len);
    memcpy(jpg_buf + thumb_file_off, jpg_th, jpg_th_len);

    /* 2. Synthetic P1000002.MP4: ftyp(16) + mdat(8192) + moov(mvhd 10s + trak/tkhd 3840x2160 + udta/PANA thumb) */
    static uint8_t mp4_buf[12288];
    memset(mp4_buf, 0, sizeof(mp4_buf));
    uint8_t vid_th[96];
    uint32_t vid_th_len = make_synthetic_thumb_jpeg(vid_th, 0x55u);
    uint32_t p = 0u;
    ltls_wr32be(mp4_buf + p, 16u); memcpy(mp4_buf + p + 4u, "ftypisom", 8u); p += 16u;
    ltls_wr32be(mp4_buf + p, 8192u); memcpy(mp4_buf + p + 4u, "mdat", 4u); p += 8192u;
    uint32_t moov_off = p;
    memcpy(mp4_buf + p + 4u, "moov", 4u); p += 8u;
    /* mvhd v0 (108 B): timescale=1000 @ +16, duration=10000 @ +20 -> 10s */
    ltls_wr32be(mp4_buf + p, 108u); memcpy(mp4_buf + p + 4u, "mvhd", 4u);
    ltls_wr32be(mp4_buf + p + 20u, 1000u);
    ltls_wr32be(mp4_buf + p + 24u, 10000u);
    p += 108u;
    /* trak(100B) -> tkhd v0 (92 B): width=3840.0 @ +80, height=2160.0 @ +84 (from "tkhd") */
    ltls_wr32be(mp4_buf + p, 100u); memcpy(mp4_buf + p + 4u, "trak", 4u); p += 8u;
    ltls_wr32be(mp4_buf + p, 92u);  memcpy(mp4_buf + p + 4u, "tkhd", 4u);
    ltls_wr16be(mp4_buf + p + 4u + 80u, 3840u);
    ltls_wr16be(mp4_buf + p + 4u + 84u, 2160u);
    p += 92u;
    /* udta/PANA embedded thumbnail JPEG */
    memcpy(mp4_buf + p + 4u, "udta", 4u);
    memcpy(mp4_buf + p + 12u, "PANA", 4u);
    memcpy(mp4_buf + p + 24u, vid_th, vid_th_len);
    ltls_wr32be(mp4_buf + p, 24u + vid_th_len);
    p += 24u + vid_th_len;
    ltls_wr32be(mp4_buf + moov_off, p - moov_off);

    g_mgal_files[0].path = "A:\\DCIM\\100_PANA\\P1000001.JPG";
    g_mgal_files[0].data = jpg_buf;
    g_mgal_files[0].len  = sizeof(jpg_buf);
    g_mgal_files[1].path = "A:\\DCIM\\100_PANA\\P1000002.MP4";
    g_mgal_files[1].data = mp4_buf;
    g_mgal_files[1].len  = p;

    S5CoreApi api;
    memset(&api, 0, sizeof(api));
    api.dir_list   = mgal_dir_list;
    api.file_open  = mgal_file_open;
    api.file_read  = mgal_file_read;
    api.file_seek  = mgal_file_seek;
    api.file_close = mgal_file_close;

    LabGalState gal;
    memset(&gal, 0, sizeof(gal));
    gal.api          = &api;
    gal.scanned_slot = 0xFFu;
    lab_gal_scan(&gal, 1);
    assert(gal.item_count == 2u);
    assert(gal.items[0].type == LAB_GAL_TYPE_JPG && strcmp(gal.items[0].base, "P1000001") == 0);
    assert(gal.items[1].type == LAB_GAL_TYPE_MP4 && strcmp(gal.items[1].base, "P1000002") == 0);

    /* Verify fast 16 KiB EXIF seek for JPG + moov/udta/PANA thumb for MP4 */
    static uint8_t th_out[65536];
    uint32_t jlen = lab_gal_extract_exif_thumb(&gal, gal.items[0].obj_id, th_out, sizeof(th_out));
    assert(jlen == jpg_th_len && memcmp(th_out, jpg_th, jpg_th_len) == 0);
    uint32_t vlen = lab_gal_extract_exif_thumb(&gal, gal.items[1].obj_id, th_out, sizeof(th_out));
    assert(vlen == vid_th_len && memcmp(th_out, vid_th, vid_th_len) == 0);

    /* Verify MP4 mvhd duration + tkhd 4K resolution + 32-bit bitrate + binary 601B entry */
    uint32_t vdur = lab_gal_probe_vid_dur(&gal, &gal.items[1]);
    assert(vdur == 10u && gal.items[1].vid_w == 3840u && gal.items[1].vid_h == 2160u);
    assert(lab_gal_calc_vid_bitrate(&gal.items[1], vdur) == 1000000u); /* min clamp */
    LabGalItem big_vid = gal.items[1];
    big_vid.jpg_size = 35000000u; /* 35 MB / 10 s = 28 Mbps */
    assert(lab_gal_calc_vid_bitrate(&big_vid, 10u) == 28000000u);

    uint8_t ent_v[LAB_GAL_ENTRY_601], ent_j[LAB_GAL_ENTRY_601];
    lab_gal_write_entry(&gal, ent_v, sizeof(ent_v), &gal.items[1], 0);
    lab_gal_write_entry(&gal, ent_j, sizeof(ent_j), &gal.items[0], 0);
    assert(ent_v[37] == LAB_GAL_TYPE_MP4 && s5_rd_u32le(ent_v + 57u) == 1000000u);
    assert(s5_rd_u32le(ent_v + 75u) == ((3840u << 16) | 2160u) && ent_v[84u + 515u] == 0u);
    assert(ent_j[37] == LAB_GAL_TYPE_JPG && s5_rd_u32le(ent_j + 57u) == 0u && ent_j[84u + 515u] == 1u);

    /* Verify HTTP JSON gallery item output for MP4 (iPhone LUMIX Lab compatibility) */
    static LabHttpServer h;
    memset(&h, 0, sizeof(h));
    h.api = &api;
    h.gal = &gal;
    uint8_t jbuf[1024];
    uint32_t jpos = 0u;
    lht_append_gal_item_json(&h, jbuf, &jpos, sizeof(jbuf) - 1u, &gal.items[1]);
    jbuf[jpos] = '\0';
    assert(strstr((const char *)jbuf, "\"OriginalFileName\":\"P1000002.MP4\"") != NULL);
    assert(strstr((const char *)jbuf, "\"Type\":4,") != NULL);
    assert(strstr((const char *)jbuf, "\"Time\":\"000010\"") != NULL);
    assert(strstr((const char *)jbuf, "\"Resolution\":\"3840x2160\"") != NULL);
    assert(strstr((const char *)jbuf, "\"Orientation\":0,") != NULL);
    assert(strstr((const char *)jbuf, "\"BitRate\":\"1000000\",") != NULL);

    /* Verify 32-slot thumbnail LRU cache hit, RW2/scan_gen invalidation, and eviction */
    uint8_t tc_out[128];
    lht_tcache_put(&h, gal.items[0].obj_id, &gal.items[0], jpg_th, jpg_th_len);
    assert(lht_tcache_get(&h, gal.items[0].obj_id, &gal.items[0], tc_out, sizeof(tc_out)) == jpg_th_len);
    assert(memcmp(tc_out, jpg_th, jpg_th_len) == 0);
    LabGalItem changed = gal.items[0];
    changed.jpg_size += 1u;
    assert(lht_tcache_get(&h, changed.obj_id, &changed, tc_out, sizeof(tc_out)) == 0u);
    /* RAW-only (.RW2) items share jpg_size==0: raw_size and scan_gen must prevent false hits */
    LabGalItem rw2_a;
    memset(&rw2_a, 0, sizeof(rw2_a));
    rw2_a.obj_id = 42u; rw2_a.type = LAB_GAL_TYPE_RAW; rw2_a.has_raw = 1u; rw2_a.raw_size = 33000000u;
    lht_tcache_put(&h, rw2_a.obj_id, &rw2_a, jpg_th, jpg_th_len);
    assert(lht_tcache_get(&h, rw2_a.obj_id, &rw2_a, tc_out, sizeof(tc_out)) == jpg_th_len);
    LabGalItem rw2_b = rw2_a;
    rw2_b.raw_size = 34000000u;
    assert(lht_tcache_get(&h, rw2_b.obj_id, &rw2_b, tc_out, sizeof(tc_out)) == 0u);
    gal.slot_cache[0].scan_gen++;
    assert(lht_tcache_get(&h, rw2_a.obj_id, &rw2_a, tc_out, sizeof(tc_out)) == 0u);
    /* Oversized replacement invalidates any prior cached entry for that obj_id */
    lht_tcache_put(&h, rw2_a.obj_id, &rw2_a, jpg_th, jpg_th_len);
    assert(lht_tcache_get(&h, rw2_a.obj_id, &rw2_a, tc_out, sizeof(tc_out)) == jpg_th_len);
    lht_tcache_put(&h, rw2_a.obj_id, &rw2_a, jpg_th, LAB_HTTP_TCACHE_MAX + 1u);
    assert(lht_tcache_get(&h, rw2_a.obj_id, &rw2_a, tc_out, sizeof(tc_out)) == 0u);
    for (uint32_t i = 0u; i < LAB_HTTP_TCACHE_SLOTS + 4u; ++i) {
        LabGalItem fake = gal.items[0];
        fake.obj_id = 500u + i;
        lht_tcache_put(&h, fake.obj_id, &fake, jpg_th, jpg_th_len);
    }
    assert(lht_tcache_get(&h, gal.items[0].obj_id, &gal.items[0], tc_out, sizeof(tc_out)) == 0u);
}

typedef struct {
    int   order[8];
    int   n;
    int   timer_hits;
} SchedTestCtx;

typedef struct {
    SchedTestCtx *st;
    int           id;
} SchedJobArg;

typedef struct {
    uintptr_t addr;
    int32_t   owner_slot;
} MockPcOwner;

static MockPcOwner v_mock_pc_owners[8];
static uint32_t    v_mock_pc_owner_cnt = 0u;

static void mock_pc_owners_reset(void) {
    v_mock_pc_owner_cnt = 0u;
}

static void mock_pc_owner_add(uintptr_t addr, int32_t slot) {
    if (v_mock_pc_owner_cnt < 8u) {
        v_mock_pc_owners[v_mock_pc_owner_cnt].addr = addr & ~(uintptr_t)1u;
        v_mock_pc_owners[v_mock_pc_owner_cnt].owner_slot = slot;
        v_mock_pc_owner_cnt++;
    }
}

int32_t s5_plugin_find_owner_by_pc(uintptr_t pc) {
    uintptr_t a = pc & ~(uintptr_t)1u;
    for (uint32_t i = 0u; i < v_mock_pc_owner_cnt; ++i) {
        if (v_mock_pc_owners[i].addr == a)
            return v_mock_pc_owners[i].owner_slot;
    }
    return -1;
}

static void sched_test_job(void *ctx) {
    assert(s5_sched_is_busy() == 1);
    assert(s5_sched_is_owner_busy(3) == 1 && s5_sched_is_owner_busy(4) == 0);
    SchedJobArg *arg = (SchedJobArg *)ctx;
    if (arg->st->n < 8) arg->st->order[arg->st->n++] = arg->id;
}

static void sched_test_timer(void *ctx, uint32_t now_ms) {
    (void)now_ms;
    assert(s5_sched_is_busy() == 1);
    assert(s5_sched_is_owner_busy(3) == 1 && s5_sched_is_owner_busy(4) == 0);
    SchedTestCtx *st = (SchedTestCtx *)ctx;
    st->timer_hits++;
}

static void sched_rt_plugin_job(void *ctx) { (void)ctx; }
static void sched_rt_plugin_timer(void *ctx, uint32_t now_ms) { (void)ctx; (void)now_ms; }

static void test_sched_and_sync(void) {
    /* 1. Verify S5TryLock / S5TaskMutex / S5IrqSpinlock basic semantics */
    S5TryLock tl = S5_TRYLOCK_INIT;
    assert(s5_trylock_acquire(&tl) == 1);
    assert(s5_trylock_acquire(&tl) == 0);
    s5_trylock_release(&tl);
    assert(s5_trylock_acquire(&tl) == 1);
    s5_trylock_release(&tl);

    S5TaskMutex mtx = S5_TASK_MUTEX_INIT;
    s5_mutex_lock(&mtx);
    s5_mutex_unlock(&mtx);

    S5IrqSpinlock irq = S5_IRQ_SPINLOCK_INIT;
    uint32_t fl = s5_irq_lock_acquire(&irq);
    s5_irq_lock_release(&irq, fl);

    /* 2. Verify s5_sched periodic timers + priority/delay deferred jobs + owner release */
    s5_sched_init();
    SchedTestCtx ctx;
    memset(&ctx, 0, sizeof(ctx));

    /* Advance baseline clock to 1000 ms */
    assert(s5_sched_tick(1000u) == 0u);

    s5_sched_set_loading_owner(3);
    S5SchedHandle th = s5_sched_add_timer(50u, sched_test_timer, &ctx);
    assert(th != S5_SCHED_INVALID_HANDLE);

    SchedJobArg j_low  = { &ctx, 1 };
    SchedJobArg j_high = { &ctx, 2 };
    SchedJobArg j_dly  = { &ctx, 3 };
    assert(s5_sched_post_deferred(0u,   S5_SCHED_PRIO_LOW,  sched_test_job, &j_low)  == S5_OK);
    assert(s5_sched_post_deferred(0u,   S5_SCHED_PRIO_HIGH, sched_test_job, &j_high) == S5_OK);
    assert(s5_sched_post_deferred(200u, S5_SCHED_PRIO_HIGH, sched_test_job, &j_dly)  == S5_OK);

    /* At t=1000: arm timer (0 fires yet), run high then low immediate jobs, keep delayed job pending */
    assert(s5_sched_tick(1000u) == 2u);
    assert(ctx.n == 2 && ctx.order[0] == 2 && ctx.order[1] == 1);
    assert(ctx.timer_hits == 0);

    /* At t=1050: timer fires once; delayed job still waiting for t=1200 */
    assert(s5_sched_tick(1050u) == 1u);
    assert(ctx.timer_hits == 1 && ctx.n == 2);

    /* Release owner 3: must cancel BOTH timer AND delayed job cleanly! */
    assert(s5_sched_release_owner(3) == 2u);
    assert(s5_sched_tick(1300u) == 0u);
    assert(ctx.timer_hits == 1 && ctx.n == 2);

    S5SchedStats st;
    s5_sched_get_stats(&st);
    assert(st.active_timers == 0u && st.pending_jobs == 0u && st.jobs_run == 2u && st.timers_fired == 1u);
    assert(s5_sched_is_busy() == 0);
    assert(s5_sched_is_owner_busy(3) == 0 && s5_sched_is_owner_busy(4) == 0);

    /* P1-1: Runtime PC-first owner resolution when s_loading_owner == -1 (prevents orphan-timer UAF) */
    s5_sched_set_loading_owner(-1);
    mock_pc_owners_reset();
    mock_pc_owner_add((uintptr_t)sched_rt_plugin_timer, 5);
    mock_pc_owner_add((uintptr_t)sched_rt_plugin_job,   5);
    S5SchedHandle rt_t = s5_sched_add_timer(100u, sched_rt_plugin_timer, 0);
    assert(rt_t != S5_SCHED_INVALID_HANDLE);
    assert(s5_sched_post_deferred(500u, S5_SCHED_PRIO_LOW, sched_rt_plugin_job, 0) == S5_OK);

    /* P2-8: Cross-plugin owner isolation on del_timer / set_timer_enabled + 24-slot capacity */
    s5_sched_set_loading_owner(2);
    assert(s5_sched_set_timer_enabled(rt_t, 0) == S5_ERR_INVAL);
    assert(s5_sched_del_timer(rt_t)            == S5_ERR_INVAL);
    s5_sched_set_loading_owner(5);
    assert(s5_sched_set_timer_enabled(rt_t, 0) == S5_OK);
    assert(s5_sched_set_timer_enabled(rt_t, 1) == S5_OK);
    s5_sched_set_loading_owner(-1);
    assert(s5_sched_release_owner(5) == 2u); /* Both runtime-registered items reclaimed cleanly! */
    assert(S5_SCHED_MAX_TIMERS == 24u);
    for (uint32_t ti = 0u; ti < S5_SCHED_MAX_TIMERS; ++ti) {
        assert(s5_sched_add_timer(100u, sched_rt_plugin_timer, 0) != S5_SCHED_INVALID_HANDLE);
    }
    assert(s5_sched_add_timer(100u, sched_rt_plugin_timer, 0) == S5_SCHED_INVALID_HANDLE);
    assert(s5_sched_release_owner(5) == S5_SCHED_MAX_TIMERS);
    mock_pc_owners_reset();
    s5_sched_shutdown();

    /* P2-11: s5_log_str caps single write length to 256 B under IRQ spinlock */
    {
        s5_log_set_enabled(1);
        char big[400];
        memset(big, 'Z', sizeof(big) - 1u);
        big[sizeof(big) - 1u] = '\0';
        uint32_t seq0 = 0u, seq1 = 0u;
        char before[4096], after[4096];
        uint32_t n0 = s5_log_read_linear(before, sizeof(before), &seq0);
        s5_log_str(big);
        uint32_t n1 = s5_log_read_linear(after, sizeof(after), &seq1);
        assert(seq1 == seq0 + 1u);
        assert(n1 >= n0 && (n1 - n0) <= 256u);
        s5_log_set_enabled(0);
    }

    /* 3. Verify ABI v3 Service Registry (Core protection, peer isolation, consumer borrow guard) */
    s5_service_init();
    static const int k_core_svc = 42;
    static const int k_plg_svc  = 99;
    static const int k_rt_svc   = 77;
    assert(s5_service_register(S5_SVC_SYS, 1u, &k_core_svc) == S5_OK);
    assert(s5_service_register(S5_SVC_SYS, 1u, &k_plg_svc)  == S5_ERR_BUSY); /* dup rejected */
    assert(s5_service_query(S5_SVC_SYS, 1u) == &k_core_svc);
    assert(s5_service_query(S5_SVC_SYS, 2u) == 0); /* min_version gate */
    s5_service_set_loading_owner(2);
    assert(s5_service_unregister(S5_SVC_SYS) == S5_ERR_INVAL); /* plugin cannot remove Core svc */
    assert(s5_service_register(0x314D5544u, 2u, &k_plg_svc) == S5_OK);
    assert(s5_service_query(0x314D5544u, 2u) == &k_plg_svc);
    assert(s5_service_has_consumers(2) == 0u); /* self-query does not block own unload */

    /* P1-2: Plugin 3 queries Plugin 2's service -> cannot unregister it, and blocks Plugin 2 unload! */
    s5_service_set_loading_owner(3);
    assert(s5_service_unregister(S5_SVC_SYS)  == S5_ERR_INVAL); /* cannot remove Core svc */
    assert(s5_service_unregister(0x314D5544u) == S5_ERR_INVAL); /* cannot remove Plugin 2's svc */
    assert(s5_service_query(0x314D5544u, 2u)  == &k_plg_svc);
    assert(s5_service_has_consumers(2) == (1u << 3));

    /* Plugin 2 cannot unregister OR atomic-try-release while Plugin 3 holds a borrowed vtable pointer */
    s5_service_set_loading_owner(2);
    assert(s5_service_unregister(0x314D5544u) == S5_ERR_BUSY);
    assert(s5_service_try_release_owner(2)    == S5_ERR_BUSY);
    assert(s5_service_query(0x314D5544u, 2u)  == &k_plg_svc); /* Still intact after BUSY! */

    /* Unloading consumer Plugin 3 clears its borrow bit -> Plugin 2 atomic try-release succeeds */
    s5_service_release_consumer(3);
    assert(s5_service_has_consumers(2) == 0u);

    /* Runtime PC-based service registration (when s_svc_loading_owner == -1) still tracks owner */
    s5_service_set_loading_owner(-1);
    mock_pc_owners_reset();
    mock_pc_owner_add((uintptr_t)&k_rt_svc, 4);
    assert(s5_service_register(0x324D5544u, 1u, &k_rt_svc) == S5_OK);
    assert(s5_service_count() == 3u);
    assert(s5_service_release_owner(4) == 1u);
    assert(s5_service_query(0x324D5544u, 1u) == 0);
    mock_pc_owners_reset();

    assert(s5_service_count() == 2u);
    assert(s5_service_try_release_owner(2) == S5_OK);
    assert(s5_service_query(0x314D5544u, 1u) == 0);
    assert(s5_service_query(S5_SVC_SYS, 1u) == &k_core_svc);
    s5_service_set_loading_owner(-1);
    s5_service_shutdown();

    /* 4. Verify UI hybrid inline->heap promotion (>16 pages & >32 items -> up to 64/512) & KV 240+ entries */
    s5_heap_init();
    s5_ui_init();
    s5_ui_set_loading_owner(1);
    S5UiHandle last_pg = S5_UI_INVALID_HANDLE;
    for (uint32_t p = 0u; p < 24u; ++p) {
        last_pg = s5_ui_add_l1_tab("Tab", 0x54414200u + p);
        assert(last_pg >= 0);
    }
    assert(g_ui_state.page_count == 25u); /* root + 24 promoted pages */
    for (uint32_t it = 0u; it < 280u; ++it) {
        S5UiItemSpec sp;
        memset(&sp, 0, sizeof(sp));
        sp.plugin_fourcc = 0x54414200u;
        sp.item_id = (uint16_t)(it + 1u);
        sp.kind = S5_UI_INFO;
        sp.label = "Item";
        assert(s5_ui_register_item(last_pg, &sp) >= 0);
    }
    assert(g_ui_state.total_item_count == 280u);
    assert(g_ui_state.item_count == 255u); /* saturated legacy uint8_t mirror */
    s5_ui_rollback_owner(1);
    assert(g_ui_state.page_count == 1u && g_ui_state.total_item_count == 0u && g_ui_state.item_count == 0u);
    s5_ui_shutdown();

    vsd_reset();
    s5_kv_init(0u);
    S5KvHandle kh = s5_kv_open_internal("scale_mod", 1u);
    assert(kh != S5_KV_INVALID_HANDLE);
    for (uint32_t e = 0u; e < 240u; ++e) {
        char k[16];
        snprintf(k, sizeof(k), "k_%u", e);
        assert(s5_kv_set_i32(kh, k, (int32_t)(e * 7u)) == S5_KV_OK);
    }
    assert(g_kv_state.entry_count == 240u);
    int32_t kv_v = 0;
    assert(s5_kv_get_i32(kh, "k_239", &kv_v) == S5_KV_OK && kv_v == (int32_t)(239u * 7u));
    s5_kv_shutdown();
    s5_heap_shutdown();
}

static void test_fs_v2_ops(void) {
    vsd_reset();
    static const uint8_t payload[12] = "HELLO_FS_V2";
    assert(s5_file_write_all("A:\\MODS\\TMP.BIN", payload, 12u) == S5_OK);
    assert(s5_file_exists("A:\\MODS\\TMP.BIN") == 1);
    assert(s5_file_exists("A:\\MODS\\NOPE.BIN") == 0);
    assert(s5_file_exists("A:\\MODS\\TOOLONGNAME.BIN") == 0);
    assert(s5_dir_exists("A:\\MODS") == 1);
    assert(s5_dir_exists("A:\\NOPE") == 0);

    uint32_t fd = 0u;
    uint64_t sz64 = 0u;
    assert(s5_file_open("A:\\MODS\\TMP.BIN", S5_FOPEN_READ, &fd) == S5_OK);
    assert(s5_file_size64(fd, &sz64) == S5_OK && sz64 == 12u);
    s5_file_stream_close(fd);

    /* Unlink enforces 8.3 & MC801E.UPD safety firewall */
    assert(s5_file_unlink("A:\\MC801E.UPD") == S5_ERR_INVAL);
    assert(s5_file_unlink("A:\\TOOLONGFILE.BIN") == S5_ERR_INVAL);
    assert(s5_file_unlink("A:\\MODS\\TMP.BIN") == S5_OK);
    assert(s5_file_exists("A:\\MODS\\TMP.BIN") == 0);
}

static void test_gl_lookup(void) {
    /* Synthetic firmware string pool + symbol table covering valid, OOB, and Thumb-bit cases */
    uint8_t img[256];
    memset(img, 0, sizeof(img));
    const uint32_t base = S5_FW_PROG_VA_LO;
    memcpy(img + 0x10, "eglSwapBuffers", 15u);
    memcpy(img + 0x30, "vgDrawPath", 11u);
    memcpy(img + 0x50, "glDrawArrays", 13u);
    /* Non-NUL-terminated string touching exact end of image (ASan bounds check!) */
    memcpy(img + sizeof(img) - 4u, "glXX", 4u);

    const S5FwGlSymEntry tbl[6] = {
        { 0x00000000u,  base + 0xA0u },         /* OOB name_va -> skipped */
        { base + 0x10u, 0x09000000u  },         /* OOB fn_va   -> skipped */
        { base + (uint32_t)(sizeof(img) - 4u), base + 0xC0u }, /* unterminated EOF -> must not match or OOB read */
        { base + 0x10u, base + 0x80u },         /* even fn_va  -> Thumb bit 0 set */
        { base + 0x30u, base + 0x91u },         /* odd fn_va   -> preserved */
        { base + 0x50u, base + 0xB4u },
    };
    assert(s5_gl_lookup_in_image(tbl, tbl + 6, img, base, sizeof(img), NULL) == 0u);
    assert(s5_gl_lookup_in_image(tbl, tbl + 6, img, base, sizeof(img), "") == 0u);
    assert(s5_gl_lookup_in_image(tbl, tbl + 6, img, base, sizeof(img), "missingSym") == 0u);
    assert(s5_gl_lookup_in_image(tbl, tbl + 6, img, base, sizeof(img), "glXX") == 0u);
    assert(s5_gl_lookup_in_image(tbl, tbl + 6, img, base, sizeof(img), "eglSwapBuffers") == (uintptr_t)(base + 0x81u));
    assert(s5_gl_lookup_in_image(tbl, tbl + 6, img, base, sizeof(img), "vgDrawPath")     == (uintptr_t)(base + 0x91u));
    assert(s5_gl_lookup_in_image(tbl, tbl + 6, img, base, sizeof(img), "glDrawArrays")   == (uintptr_t)(base + 0xB5u));
}

static void test_burst_logic(void) {
    /* 1. Override decision matrix & strict passthrough guards */
    assert(burst_compute_used_vd(4u, BURST_MODE_STOCK, 1u, 0u, 1u, 0u) == 4u);
    assert(burst_compute_used_vd(4u, BURST_MODE_0VD,   1u, 0u, 1u, 0u) == 0u);
    assert(burst_compute_used_vd(4u, BURST_MODE_1VD,   1u, 0u, 1u, 0u) == 1u);
    assert(burst_compute_used_vd(4u, BURST_MODE_2VD,   1u, 0u, 1u, 0u) == 2u);
    assert(burst_compute_used_vd(0u, BURST_MODE_2VD,   1u, 0u, 1u, 0u) == 0u); /* never raises orig_vd */
    assert(burst_compute_used_vd(1u, BURST_MODE_2VD,   1u, 0u, 1u, 0u) == 1u);
    assert(burst_compute_used_vd(1u, BURST_MODE_0VD,   0u, 0u, 1u, 0u) == 1u); /* M-SH passthrough */
    assert(burst_compute_used_vd(4u, BURST_MODE_0VD,   1u, 1u, 1u, 0u) == 4u); /* AFC passthrough */
    assert(burst_compute_used_vd(6u, BURST_MODE_0VD,   1u, 0u, 0u, 0u) == 6u); /* Burst-M/L passthrough */
    assert(burst_compute_used_vd(4u, BURST_MODE_0VD,   1u, 0u, 1u, 1u) == 4u); /* deinited passthrough */

    /* 2. delta_us: SP804 normal, 32-bit wrap, glitch fallback, tick fallback, clamp */
    uint8_t hw_used = 0u;
    /* 84000 us * 1.6875 MHz = 141750 ticks */
    uint32_t dt = burst_delta_us(1000u, 500000u, 1u, 1084u, 500000u - 141750u, 1u, &hw_used);
    assert(hw_used == 1u && dt == 84000u);
    /* 32-bit down-counter wraparound: raw0=100, raw1=100 - 141750 mod 2^32 */
    dt = burst_delta_us(2000u, 100u, 1u, 2084u, (uint32_t)(100u - 141750u), 1u, &hw_used);
    assert(hw_used == 1u && dt == 84000u);
    /* SP804 reload glitch (> 20 ms disagreement with d_ms=10ms -> fallback to tick) */
    dt = burst_delta_us(3000u, 1000000u, 1u, 3010u, 1000000u - 168750u, 1u, &hw_used);
    assert(hw_used == 0u && dt == 10000u);
    /* d_ms >= 2000 uses RTOS tick even when hw=1; clamp > 4000000ms; uint32 ms wrap */
    dt = burst_delta_us(1000u, 900000u, 1u, 3500u, 100000u, 1u, &hw_used);
    assert(hw_used == 0u && dt == 2500000u);
    dt = burst_delta_us(100u, 0u, 0u, 4500100u, 0u, 0u, &hw_used);
    assert(hw_used == 0u && dt == BURST_MAX_FALLBACK_MS * 1000u);
    dt = burst_delta_us(0xFFFFFFF0u, 0u, 0u, 0x00000010u, 0u, 0u, &hw_used);
    assert(hw_used == 0u && dt == 32000u);

    /* 3. Formatting helpers (overflow safety + nearest-hundredth rounding + tiny caps) */
    char sbuf[32];
    uint32_t pos = 0u;
    burst_append_ms_1dec(sbuf, &pos, sizeof(sbuf), 150049u);
    assert(strcmp(sbuf, "150.0") == 0);
    pos = 0u;
    burst_append_ms_1dec(sbuf, &pos, sizeof(sbuf), 150050u);
    assert(strcmp(sbuf, "150.1") == 0);
    pos = 0u;
    burst_append_ms_1dec(sbuf, &pos, sizeof(sbuf), 0xFFFFFFFFu); /* no wraparound UB */
    assert(strcmp(sbuf, "4294967.2") == 0 || strcmp(sbuf, "4294967.3") == 0);

    pos = 0u;
    burst_append_fps_2dec(sbuf, &pos, sizeof(sbuf), 0u);
    assert(strcmp(sbuf, "0.00") == 0);
    pos = 0u;
    burst_append_fps_2dec(sbuf, &pos, sizeof(sbuf), 150000u);
    assert(strcmp(sbuf, "6.67") == 0);
    pos = 0u;
    burst_append_fps_2dec(sbuf, &pos, sizeof(sbuf), 84000u);
    assert(strcmp(sbuf, "11.90") == 0);
    pos = 0u;
    burst_append_fps_2dec(sbuf, &pos, sizeof(sbuf), 50000000u);
    assert(strcmp(sbuf, "0.02") == 0);
    pos = 0u;
    burst_append_fps_2dec(sbuf, &pos, sizeof(sbuf), 0xFFFFFFFFu);
    assert(strcmp(sbuf, "0.00") == 0);

    char tiny[4] = { 'X', 'X', 'X', 'X' };
    assert(burst_format_log(NULL, 0, tiny, sizeof(tiny)) == 0u);
    BurstSession dummy;
    s5_memzero(&dummy, (uint32_t)sizeof(dummy));
    burst_format_session_summary(&dummy, tiny, sizeof(tiny));
    assert(tiny[3] == '\0' || strlen(tiny) < sizeof(tiny));

    /* 4. Session & frame state machine: unshot reuse, gap split, shot_idx reset, rings, saturation */
    static BurstState st;
    burst_state_reset(&st);
    assert(burst_find_latest_measured_session(&st) == NULL);

    /* Multiple unshot mode dials reuse slot 0 (session_id stays 1) */
    (void)burst_open_session(&st, BURST_MODE_STOCK, 1u, 0u, 1u, 1u, 4u, 4u);
    (void)burst_open_session(&st, BURST_MODE_1VD,   1u, 0u, 1u, 1u, 4u, 1u);
    assert(st.sess_head == 1u);
    /* Shoot 20 sessions x 5 frames to exercise 16-session ring and 64-frame ring */
    uint32_t tick_ms = 10000u;
    for (uint32_t s = 0u; s < 20u; ++s) {
        uint8_t m = (s == 0u) ? BURST_MODE_STOCK : BURST_MODE_0VD;
        uint8_t uvd = (s == 0u) ? 4u : 0u;
        uint32_t wms = (s == 0u) ? 65u : 0u;
        uint32_t bms = (s == 0u) ? 85u : 84u;
        (void)burst_open_session(&st, m, 1u, 0u, 1u, 1u, 4u, uvd);
        for (uint32_t f = 0u; f < 5u; ++f) {
            if (f > 0u) tick_ms += wms;
            burst_record_shot_start(&st, tick_ms, 0u, 0u, f, 1u, uvd, m);
            tick_ms += bms;
            burst_record_shot_end(&st, tick_ms, 0u, 0u, uvd, uvd);
        }
        tick_ms += 4000u;
    }
    assert(st.sess_head == 20u && st.total_frames == 100u && st.frame_head == 100u);
    const BurstSession *latest = burst_find_latest_measured_session(&st);
    assert(latest != NULL && latest->session_id == 20u && latest->interval_cnt == 4u);
    assert(latest->sum_dt_us / latest->interval_cnt == 84000u);

    /* Gap > 3000ms without explicit wait_vd call auto-splits session, and shot_idx reset splits too */
    uint32_t pre_head = st.sess_head;
    tick_ms += BURST_SESSION_GAP_MS + 10u;
    burst_record_shot_start(&st, tick_ms, 0u, 0u, 1u, 1u, 0u, BURST_MODE_0VD);
    assert(st.sess_head == pre_head + 1u);
    tick_ms += 84u;
    burst_record_shot_start(&st, tick_ms, 0u, 0u, 0u, 1u, 0u, BURST_MODE_0VD);
    assert(st.sess_head == pre_head + 2u);

    /* Format full 16-session + 64-frame log and verify no truncation within BURST_LOG_CAP */
    static char full_log[BURST_LOG_CAP];
    uint32_t log_len = burst_format_log(&st, BURST_MODE_0VD, full_log, sizeof(full_log));
    assert(log_len > 1000u && log_len < BURST_LOG_CAP - 1u);
    assert(strstr(full_log, "S20 mode=1(UNLOCK)") != NULL);
    assert(strstr(full_log, "avg=84.0ms (11.90fps)") != NULL);
    assert(strstr(full_log, "S1 ") == NULL); /* earliest 4 evicted cleanly */

    /* Saturation safety: sum_dt_us near UINT32_MAX refuses to wrap and keeps interval_cnt matched */
    burst_state_reset(&st);
    (void)burst_open_session(&st, BURST_MODE_0VD, 1u, 0u, 1u, 1u, 4u, 0u);
    burst_record_shot_start(&st, 100u, 0u, 0u, 0u, 1u, 0u, BURST_MODE_0VD);
    st.sessions[st.cur_sess_slot].sum_dt_us = 0xFFFFFFF0u;
    burst_record_shot_start(&st, 200u, 0u, 0u, 1u, 1u, 0u, BURST_MODE_0VD);
    assert(st.sessions[st.cur_sess_slot].sum_dt_us == 0xFFFFFFF0u);
    assert(st.sessions[st.cur_sess_slot].interval_cnt == 0u);

    /* Real-HW per-frame wait_vd calls (#0, #1, #2...) stay in one session when params match */
    burst_state_reset(&st);
    for (uint32_t f = 0u; f < 4u; ++f) {
        uint32_t t = 5000u + f * 84u;
        (void)burst_on_wait_vd(&st, t, f, BURST_MODE_0VD, 1u, 0u, 1u, 1u, 4u, 0u);
        burst_record_shot_start(&st, t, 0u, 0u, f, 1u, 0u, BURST_MODE_0VD);
        burst_record_shot_end(&st, t + 38u, 0u, 0u, 0u, 0u);
    }
    assert(st.sess_head == 1u);
    assert(st.sessions[st.cur_sess_slot].frame_cnt == 4u);
    assert(st.sessions[st.cur_sess_slot].interval_cnt == 3u);
    assert(st.sessions[st.cur_sess_slot].sum_dt_us / 3u == 84000u);
    /* New burst (shot_idx == 0) starts a new session */
    (void)burst_on_wait_vd(&st, 5500u, 0u, BURST_MODE_0VD, 1u, 0u, 1u, 1u, 4u, 0u);
    assert(st.sess_head == 2u);
    /* Non-monotonic shot_idx drop (e.g. 3 -> 1) and M-SH (0) -> EFC (2) switch both split session */
    burst_record_shot_start(&st, 5500u, 0u, 0u, 3u, 0u, 1u, BURST_MODE_0VD);
    (void)burst_on_wait_vd(&st, 5600u, 1u, BURST_MODE_0VD, 0u, 0u, 1u, 0u, 1u, 1u);
    assert(st.sess_head == 3u);
    burst_record_shot_start(&st, 5600u, 0u, 0u, 1u, 0u, 1u, BURST_MODE_0VD);
    (void)burst_on_wait_vd(&st, 5700u, 2u, BURST_MODE_0VD, 0u, 0u, 1u, 2u, 1u, 1u);
    assert(st.sess_head == 4u);

    /* Regression: s5_str_append* must not wrap *pos == UINT32_MAX to 0 < cap */
    char guard_buf[8] = "SAFE";
    uint32_t wrap_pos = 0xFFFFFFFFu;
    s5_str_append(guard_buf, &wrap_pos, sizeof(guard_buf), "BOOM");
    s5_str_append_ch(guard_buf, &wrap_pos, sizeof(guard_buf), '!');
    s5_str_append_u32(guard_buf, &wrap_pos, sizeof(guard_buf), 123u);
    s5_str_append_hex(guard_buf, &wrap_pos, sizeof(guard_buf), 0xABu, 2u);
    assert(wrap_pos == 0xFFFFFFFFu && strcmp(guard_buf, "SAFE") == 0);

    /* Regression: uITRON 4.0 twai_sem timeout code is E_TMOUT (-50 = ~0x31), not -31 */
    v_twai_sem_rc = -50;
    assert(s5_fw_rtos_twai_sem(0x138u, 0) == -50);
    v_twai_sem_rc = 0;
    assert(s5_fw_rtos_twai_sem(0x138u, 0) == 0);
}

/* ========================= TEST 18: INTERNATIONALIZATION (ZH / EN) ========================= */

static int32_t m_i18n_tog  = 1;
static int32_t m_i18n_enum = 1;
static int32_t m_i18n_int  = 5;
static int32_t m_i18n_get_tog(void *ctx)  { (void)ctx; return m_i18n_tog; }
static void    m_i18n_set_tog(void *ctx, int32_t v)  { (void)ctx; m_i18n_tog = v; }
static int32_t m_i18n_get_enum(void *ctx) { (void)ctx; return m_i18n_enum; }
static void    m_i18n_set_enum(void *ctx, int32_t v) { (void)ctx; m_i18n_enum = v; }
static int32_t m_i18n_get_int(void *ctx)  { (void)ctx; return m_i18n_int; }
static void    m_i18n_set_int(void *ctx, int32_t v)  { (void)ctx; m_i18n_int = v; }
static int     m_i18n_dummy_act(void *ctx, const S5KeyEvent *ev) { (void)ctx; (void)ev; return S5_KEY_CONSUME; }
static const S5TrEntry k_test_i18n_tr[] = {
    /* Sorted ascending by key to exercise O(log N) binary search path */
    TRANSLATION("t18.act",      S5_LANG_EN, "VeryLongEnglishLabelExceeding24Chars"),
    TRANSLATION("t18.act",      S5_LANG_ZH, "短标"),
    TRANSLATION("t18.body",     S5_LANG_EN, "Body"),
    TRANSLATION("t18.body",     S5_LANG_ZH, "内容"),
    TRANSLATION("t18.delay",    S5_LANG_EN, "Delay"),
    TRANSLATION("t18.delay",    S5_LANG_ZH, "延时"),
    TRANSLATION("t18.enm",      S5_LANG_EN, "Enum Item"),
    TRANSLATION("t18.enm",      S5_LANG_ZH, "枚举项"),
    TRANSLATION("t18.enm.adv",  S5_LANG_EN, "Advanced"),
    TRANSLATION("t18.enm.adv",  S5_LANG_ZH, "高级"),
    TRANSLATION("t18.enm.def",  S5_LANG_EN, "Default"),
    TRANSLATION("t18.enm.def",  S5_LANG_ZH, "默认"),
    TRANSLATION("t18.kact",     S5_LANG_EN, "Quick Action"),
    TRANSLATION("t18.kact",     S5_LANG_ZH, "快捷动作"),
    TRANSLATION("t18.live",     S5_LANG_EN, "Live Item"),
    TRANSLATION("t18.live",     S5_LANG_ZH, "实时项"),
    TRANSLATION("t18.live_val", S5_LANG_EN, "State:42"),
    TRANSLATION("t18.live_val", S5_LANG_ZH, "状态:42"),
    TRANSLATION("t18.tab",      S5_LANG_EN, "Test Tab"),
    TRANSLATION("t18.tab",      S5_LANG_ZH, "测试页"),
    TRANSLATION("t18.tab",      2u,         "テスト"),
    TRANSLATION("t18.toast",    S5_LANG_EN, "English Toast"),
    TRANSLATION("t18.toast",    S5_LANG_ZH, "中文提示"),
    TRANSLATION("t18.tog",      S5_LANG_EN, "Toggle Item"),
    TRANSLATION("t18.tog",      S5_LANG_ZH, "开关项"),
    TRANSLATION("t18.unit_s",   S5_LANG_EN, "s"),
    TRANSLATION("t18.unit_s",   S5_LANG_ZH, "秒"),
};

static int32_t m_i18n_live_val = 42;
static int32_t m_i18n_get_live(void *ctx) { (void)ctx; return m_i18n_live_val; }
static void    m_i18n_fmt_live(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    const char *s = s5_ui_tr("t18.live_val");
    snprintf(buf, max_len, "%s", s);
}

static S5SysSvc  m_i18n_sys_v1;
static S5HookSvc m_i18n_hook_v1;
static S5UiSvc   m_i18n_ui_svc;
static const void *m_i18n_query_svc(uint32_t fourcc, uint32_t min_ver) {
    (void)min_ver;
    if (fourcc == S5_SVC_SYS)  return &m_i18n_sys_v1;
    if (fourcc == S5_SVC_HOOK) return &m_i18n_hook_v1;
    if (fourcc == S5_SVC_UI)   return &m_i18n_ui_svc;
    return NULL;
}

static void test_i18n(void) {
    /* 1. Translation table registration, validation, extensibility, EN fallback, and rollback */
    vsd_reset();
    s5_kv_init(0u);
    s5_key_init();
    s5_ui_init();
    s5_var_osd_ready_flag_mock = 1u;
    s5_var_osd_lang_id_mock = S5_OSD_LANG_ID_SC; /* 6 = SC */

    /* Validation edge cases */
    assert(s5_ui_register_translations(NULL, 1u) == S5_ERR_INVAL);
    assert(s5_ui_register_translations(k_test_i18n_tr, 0u) == S5_ERR_INVAL);
    assert(s5_ui_register_translations(k_test_i18n_tr, S5_TR_MAX_PER_TABLE + 1u) == S5_ERR_INVAL);
    {
        static const S5TrEntry bad_empty_key[] = { TRANSLATION("", S5_LANG_EN, "X") };
        static const S5TrEntry bad_null_txt[]  = { TRANSLATION("bad.k", S5_LANG_EN, NULL) };
        static const S5TrEntry bad_empty_txt[] = { TRANSLATION("bad.e", S5_LANG_EN, "") };
        assert(s5_ui_register_translations(bad_empty_key, 1u) == S5_ERR_INVAL);
        assert(s5_ui_register_translations(bad_null_txt, 1u) == S5_ERR_INVAL);
        assert(s5_ui_register_translations(bad_empty_txt, 1u) == S5_ERR_INVAL);
    }
    assert(s5_ui_is_tr_active() == 0);

    /* Core built-in keys available immediately after s5_ui_init() (sorted O(log N) lookup + ch0 fast-reject) */
    assert(strcmp(s5_ui_tr_lang("CORE.settings", S5_LANG_ZH), "全局设置") == 0);
    assert(strcmp(s5_ui_tr_lang("CORE.settings", S5_LANG_EN), "Settings") == 0);
    assert(strcmp(s5_ui_tr_lang("CORE.settings", 2u), "Settings") == 0); /* Future lang -> EN fallback */
    assert(strcmp(s5_ui_tr_lang("CORE.missing", S5_LANG_EN), "CORE.missing") == 0); /* Same-prefix miss */
    assert(strcmp(s5_ui_tr_lang("PlainASCII", S5_LANG_EN), "PlainASCII") == 0); /* ch0 fast-reject */
    assert(strcmp(s5_ui_tr_lang("简体中文", S5_LANG_EN), "简体中文") == 0); /* Non-ASCII ch0 fast-reject */
    assert(strcmp(s5_ui_tr_lang(NULL, S5_LANG_EN), "") == 0);

    /* Unsorted plugin table (linear fallback) + non-ASCII key + owner rollback + ch0 mask rebuild */
    {
        static const S5TrEntry k_tmp_tr[] = {
            TRANSLATION("tmp.z",     S5_LANG_ZH, "末"),
            TRANSLATION("tmp.z",     S5_LANG_EN, "Last"),
            TRANSLATION("tmp.a",     S5_LANG_ZH, "首"),
            TRANSLATION("tmp.a",     S5_LANG_EN, "First"),
            TRANSLATION("\xE6\xB5\x8B.k", S5_LANG_EN, "UTF8Key"),
        };
        s5_ui_set_loading_owner(5);
        assert(s5_ui_register_translations(k_tmp_tr, S5_TR_COUNT(k_tmp_tr)) == S5_OK);
        assert(strcmp(s5_ui_tr_lang("tmp.a", S5_LANG_ZH), "首") == 0);
        assert(strcmp(s5_ui_tr_lang("tmp.z", S5_LANG_EN), "Last") == 0);
        assert(strcmp(s5_ui_tr_lang("tmp.a", 2u), "First") == 0);
        assert(strcmp(s5_ui_tr_lang("\xE6\xB5\x8B.k", S5_LANG_ZH), "UTF8Key") == 0);
        s5_ui_rollback_owner(5);
        assert(strcmp(s5_ui_tr_lang("tmp.a", S5_LANG_ZH), "tmp.a") == 0); /* Rolled back */
        assert(strcmp(s5_ui_tr_lang("\xE6\xB5\x8B.k", S5_LANG_EN), "\xE6\xB5\x8B.k") == 0);
        assert(strcmp(s5_ui_tr_lang("CORE.settings", S5_LANG_ZH), "全局设置") == 0); /* Core intact */
        s5_ui_set_loading_owner(-1);
    }

    /* Register test plugin translation table (idempotent duplicate returns S5_OK without consuming extra slot) */
    assert(s5_ui_register_translations(k_test_i18n_tr, S5_TR_COUNT(k_test_i18n_tr)) == S5_OK);
    assert(s5_ui_register_translations(k_test_i18n_tr, S5_TR_COUNT(k_test_i18n_tr)) == S5_OK);
    assert(strcmp(s5_ui_tr_lang("t18.tab", S5_LANG_ZH), "测试页") == 0);
    assert(strcmp(s5_ui_tr_lang("t18.tab", S5_LANG_EN), "Test Tab") == 0);
    assert(strcmp(s5_ui_tr_lang("t18.tab", 2u), "テスト") == 0); /* Extensible 3rd language */
    assert(strcmp(s5_ui_tr_lang("t18.tog", 2u), "Toggle Item") == 0); /* Missing 3rd lang -> EN fallback */

    /* Table capacity exhaustion (S5_TR_MAX_TABLES) -> S5_ERR_BUSY, then rollback frees slots */
    {
        static S5TrEntry fill_tbls[S5_TR_MAX_TABLES];
        s5_ui_set_loading_owner(6);
        uint32_t added = 0u;
        for (uint32_t i = 0u; i < S5_TR_MAX_TABLES; ++i) {
            fill_tbls[i].key  = "cap.k";
            fill_tbls[i].lang = S5_LANG_EN;
            fill_tbls[i].text = "Cap";
            int rc = s5_ui_register_translations(&fill_tbls[i], 1u);
            if (rc == S5_OK) added++;
            else { assert(rc == S5_ERR_BUSY); break; }
        }
        assert(added == S5_TR_MAX_TABLES - 2u); /* Core + k_test_i18n_tr occupy 2 slots */
        assert(s5_ui_register_translations(&fill_tbls[0], 1u) == S5_OK); /* Idempotent existing ptr */
        static const S5TrEntry overflow_tr[] = { TRANSLATION("cap.ovf", S5_LANG_EN, "Ovf") };
        assert(s5_ui_register_translations(overflow_tr, 1u) == S5_ERR_BUSY);
        s5_ui_rollback_owner(6);
        assert(strcmp(s5_ui_tr_lang("t18.tab", S5_LANG_EN), "Test Tab") == 0);
        s5_ui_set_loading_owner(-1);
    }

    /* 2. Follow-System (AUTO) & Force ZH / Force EN state machine */
    S5UiHandle tab = s5_ui_add_l1_tab("t18.tab", 0x4931384Eu);
    static const char *const k_enm[] = { "t18.enm.def", "t18.enm.adv" };
    S5UiItemSpec it_tog = {
        .plugin_fourcc = 0x4931384Eu, .item_id = 1u, .kind = S5_UI_TOGGLE,
        .label = "t18.tog", .get_val = m_i18n_get_tog, .set_val = m_i18n_set_tog,
    };
    S5UiItemSpec it_enm = {
        .plugin_fourcc = 0x4931384Eu, .item_id = 2u, .kind = S5_UI_ENUM,
        .label = "t18.enm", .enum_labels = k_enm, .enum_count = 2u,
        .get_val = m_i18n_get_enum, .set_val = m_i18n_set_enum,
    };
    S5UiItemSpec it_int = {
        .plugin_fourcc = 0x4931384Eu, .item_id = 3u, .kind = S5_UI_INT,
        .label = "t18.delay", .int_min = 0, .int_max = 10, .int_step = 1,
        .int_unit = "t18.unit_s", .get_val = m_i18n_get_int, .set_val = m_i18n_set_int,
    };
    S5UiItemSpec it_act = {
        .plugin_fourcc = 0x4931384Eu, .item_id = 4u, .kind = S5_UI_ACTION,
        .label = "t18.act",
    };
    S5UiItemSpec it_live = {
        .plugin_fourcc = 0x4931384Eu, .item_id = 5u, .kind = S5_UI_INFO,
        .flags = S5_UI_FLAG_LIVE, .refresh_ms = 50u,
        .label = "t18.live", .get_val = m_i18n_get_live, .format_val = m_i18n_fmt_live,
    };
    S5UiHandle h_tog  = s5_ui_register_item(tab, &it_tog);
    S5UiHandle h_enm  = s5_ui_register_item(tab, &it_enm);
    S5UiHandle h_int  = s5_ui_register_item(tab, &it_int);
    S5UiHandle h_act  = s5_ui_register_item(tab, &it_act);
    S5UiHandle h_live = s5_ui_register_item(tab, &it_live);
    assert(h_tog >= 0 && h_enm >= 0 && h_int >= 0 && h_act >= 0 && h_live >= 0);

    S5KeyActionSpec kas = {
        .plugin_fourcc = 0x4931384Eu, .action_id = 1u,
        .label = "t18.kact",
        .default_key_id = S5_KEY_ID_FN2,
        .scope_mask = S5_KEY_SCOPE_LIVEVIEW,
        .on_action = m_i18n_dummy_act,
    };
    S5KeyHandle ah = s5_key_register_action(&kas);
    assert(ah >= 0);

    s5_ui_finalize_boot();
    assert(s5_ui_get_lang_mode() == S5_LANG_MODE_AUTO);
    assert(s5_ui_get_lang() == S5_LANG_ZH);
    assert(strcmp(s5_ui_tr("t18.tab"), "测试页") == 0);

    /* Verify Keymap L2 action label in ZH right after boot */
    S5UiRailView rv;
    s5_ui_open(tab);
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* L1 */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L1 -> Settings */
    assert(s5_ui_handle_key(S5_UI_KEY_RIGHT) == 1); /* L2 -> Plugins */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L2 -> Config */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L2 -> Keymap */
    s5_ui_get_rail_view(&rv);
    S5UiHandle km_page = rv.active_l2;
    S5UiHandle km_ids[8];
    assert(s5_ui_collect_visible_items(km_page, km_ids, 8u) >= 2u);
    assert(strcmp(s5_ui_get_item_spec(km_ids[0])->label, "t18.kact") == 0);
    assert(strcmp(s5_ui_tr(s5_ui_get_item_spec(km_ids[0])->label), "快捷动作") == 0);

    /* TC (lang_id == 7) MUST map to ZH per design */
    s5_var_osd_lang_id_mock = S5_OSD_LANG_ID_TC;
    assert(s5_ui_get_lang() == S5_LANG_ZH);

    /* EN (1), JP (0), DE (2) MUST map to EN, and Keymap key resolves live with 0 system-page refresh! */
    s5_var_osd_lang_id_mock = 1u;
    assert(s5_ui_get_lang() == S5_LANG_EN);
    assert(strcmp(s5_ui_tr("t18.tab"), "Test Tab") == 0);
    assert(strcmp(s5_ui_tr(s5_ui_get_item_spec(km_ids[0])->label), "Quick Action") == 0);

    s5_var_osd_lang_id_mock = 0u;
    assert(s5_ui_get_lang() == S5_LANG_EN);
    s5_var_osd_lang_id_mock = 2u;
    assert(s5_ui_get_lang() == S5_LANG_EN);

    /* Ready == 0 fallback in host test -> ZH */
    s5_var_osd_ready_flag_mock = 0u;
    assert(s5_ui_get_lang() == S5_LANG_ZH);
    s5_var_osd_ready_flag_mock = 1u;

    /* Force ZH overrides EN system; Force EN overrides SC system */
    s5_var_osd_lang_id_mock = 1u;
    assert(s5_ui_set_lang_mode(S5_LANG_MODE_ZH) == S5_OK);
    assert(s5_ui_get_lang() == S5_LANG_ZH);
    assert(strcmp(s5_ui_tr(s5_ui_get_item_spec(km_ids[0])->label), "快捷动作") == 0);

    s5_var_osd_lang_id_mock = S5_OSD_LANG_ID_SC;
    assert(s5_ui_set_lang_mode(S5_LANG_MODE_EN) == S5_OK);
    assert(s5_ui_get_lang() == S5_LANG_EN);
    assert(strcmp(s5_ui_tr(s5_ui_get_item_spec(km_ids[0])->label), "Quick Action") == 0);
    assert(s5_ui_set_lang_mode(99u) == S5_ERR_INVAL);

    /* 3. Live string formatting, dialogs, toasts, page titles, DISP full-text, L3 re-hash, and key descriptors */
    char vbuf[64];
    int active = 0;

    /* Currently EN */
    assert(strcmp(s5_ui_get_page_title(tab), "Test Tab") == 0);
    s5_ui_format_item_value(h_tog, vbuf, sizeof(vbuf), &active);
    assert(strcmp(vbuf, "ON") == 0);
    s5_ui_format_item_value(h_enm, vbuf, sizeof(vbuf), &active);
    assert(strcmp(vbuf, "Advanced") == 0);
    s5_ui_format_item_value(h_int, vbuf, sizeof(vbuf), &active);
    assert(strcmp(vbuf, "5 s") == 0);
    s5_ui_format_item_value(h_act, vbuf, sizeof(vbuf), &active);
    assert(strcmp(vbuf, "Run") == 0);
    assert(strcmp(s5_key_get_desc(S5_KEY_ID_FN2)->label, "Front Fn2") == 0);

    /* DISP full-text on it_act (short ZH "短标" vs long EN > 24B): EN pops resolved dialog */
    s5_ui_open(tab);
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1); /* row 1 */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1); /* row 2 */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1); /* row 3 (it_act) */
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(s5_ui_is_dialog_open() == 1);
    assert(strstr(s5_ui_get_active_dialog()->message, "VeryLongEnglishLabelExceeding24Chars") != NULL);
    assert(strcmp(s5_ui_get_active_dialog()->btn_labels[0], "Close") == 0);
    s5_ui_close_dialog();

    /* L3 Live Ticker re-hash: prime hash in EN, verify skip, then flip to ZH (same numeric val) -> MUST redraw! */
    s5_ui_on_poll_tick(100u);
    uint32_t rd_before = g_ui_state.live_diff_redraws;
    uint32_t sk_before = g_ui_state.live_skipped_nochange;
    s5_ui_on_poll_tick(100u);
    assert(g_ui_state.live_skipped_nochange == sk_before + 1u);
    assert(g_ui_state.live_diff_redraws == rd_before);
    assert(s5_ui_set_lang_mode(S5_LANG_MODE_ZH) == S5_OK);
    s5_ui_on_poll_tick(100u);
    assert(g_ui_state.live_diff_redraws == rd_before + 1u);

    /* In ZH, it_act ("短标") is NOT truncated -> DISP shows resolved toast, NOT dialog */
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(s5_ui_is_dialog_open() == 0);
    assert(strcmp(s5_ui_get_active_toast(), "当前文本已完整显示") == 0);

    s5_ui_toast("t18.toast", 1000u);
    assert(strcmp(s5_ui_get_active_toast(), "中文提示") == 0);
    assert(s5_ui_set_lang_mode(S5_LANG_MODE_EN) == S5_OK);
    s5_ui_toast("t18.toast", 1000u);
    assert(strcmp(s5_ui_get_active_toast(), "English Toast") == 0);

    S5UiDialogSpec dlg = { .message = "t18.body" };
    assert(s5_ui_show_dialog(&dlg) == 0);
    assert(strcmp(s5_ui_get_active_dialog()->title, "Notice") == 0);
    assert(strcmp(s5_ui_get_active_dialog()->message, "Body") == 0);
    assert(strcmp(s5_ui_get_active_dialog()->btn_labels[0], "OK") == 0);
    s5_ui_close_dialog();

    /* Switch live to ZH -> all values immediately reflect Chinese */
    assert(s5_ui_set_lang_mode(S5_LANG_MODE_ZH) == S5_OK);
    assert(strcmp(s5_ui_get_page_title(tab), "测试页") == 0);
    s5_ui_format_item_value(h_tog, vbuf, sizeof(vbuf), &active);
    assert(strcmp(vbuf, "开启") == 0);
    s5_ui_format_item_value(h_enm, vbuf, sizeof(vbuf), &active);
    assert(strcmp(vbuf, "高级") == 0);
    s5_ui_format_item_value(h_int, vbuf, sizeof(vbuf), &active);
    assert(strcmp(vbuf, "5 秒") == 0);
    s5_ui_format_item_value(h_act, vbuf, sizeof(vbuf), &active);
    assert(strcmp(vbuf, "执行") == 0);
    assert(strcmp(s5_key_get_desc(S5_KEY_ID_FN2)->label, "前Fn2键") == 0);

    /* 4. S5UiSvc v1 vs v2 compatibility in s5_plugin_bind_api() & S5_UI_REG_TR/TR / S5_API_REG_TR/TR */
    memset(&m_i18n_sys_v1, 0, sizeof(m_i18n_sys_v1));
    memset(&m_i18n_hook_v1, 0, sizeof(m_i18n_hook_v1));
    memset(&m_i18n_ui_svc, 0, sizeof(m_i18n_ui_svc));
    m_i18n_sys_v1.version = 1u;
    m_i18n_sys_v1.struct_size = (uint32_t)(offsetof(S5SysSvc, hw_cold_reboot) + sizeof(m_i18n_sys_v1.hw_cold_reboot));
    m_i18n_hook_v1.version = 1u;
    m_i18n_hook_v1.struct_size = (uint32_t)sizeof(S5HookSvc);
    /* v1 Core: struct_size stops at close -> bind succeeds, ui_tr==NULL, macros passthrough key cleanly */
    m_i18n_ui_svc.version = 1u;
    m_i18n_ui_svc.struct_size = (uint32_t)(offsetof(S5UiSvc, close) + sizeof(m_i18n_ui_svc.close));
    m_i18n_ui_svc.toast = s5_ui_toast;
    m_i18n_ui_svc.get_lang = s5_ui_get_lang;
    m_i18n_ui_svc.register_translations = s5_ui_register_translations;
    m_i18n_ui_svc.tr = s5_ui_tr;
    S5PluginCtx pctx = {
        .abi_major = S5_PLUGIN_ABI_MAJOR, .abi_minor = 0u, .plugin_slot = 0,
        .plugin_name = "i18ntst.s5p", .query_service = m_i18n_query_svc,
    };
    S5CoreApi bound;
    assert(s5_ui_set_lang_mode(S5_LANG_MODE_EN) == S5_OK);
    assert(s5_plugin_bind_api(&pctx, &bound) == 0);
    assert(bound.ui_toast == s5_ui_toast && bound.ui_get_lang == NULL && bound.ui_tr == NULL);
    assert(S5_UI_REG_TR(&m_i18n_ui_svc, k_test_i18n_tr) == 0);
    assert(S5_API_REG_TR(&bound, k_test_i18n_tr) == 0);
    assert(strcmp(S5_UI_TR(&m_i18n_ui_svc, "t18.tab"), "t18.tab") == 0);
    assert(strcmp(S5_API_TR(&bound, "t18.tab"), "t18.tab") == 0);
    /* v2 Core: full struct_size -> binds ui_get_lang/register_translations/tr, resolves EN & ZH */
    m_i18n_ui_svc.version = 2u;
    m_i18n_ui_svc.struct_size = (uint32_t)sizeof(S5UiSvc);
    m_i18n_ui_svc.get_lang_mode = s5_ui_get_lang_mode;
    m_i18n_ui_svc.set_lang_mode = s5_ui_set_lang_mode;
    assert(s5_plugin_bind_api(&pctx, &bound) == 0);
    assert(bound.ui_get_lang == s5_ui_get_lang && bound.ui_tr == s5_ui_tr &&
           bound.ui_register_translations == s5_ui_register_translations);
    assert(S5_UI_REG_TR(&m_i18n_ui_svc, k_test_i18n_tr) == S5_OK);
    assert(S5_API_REG_TR(&bound, k_test_i18n_tr) == S5_OK);
    assert(strcmp(S5_UI_TR(&m_i18n_ui_svc, "t18.tab"), "Test Tab") == 0);
    assert(strcmp(S5_API_TR(&bound, "t18.tab"), "Test Tab") == 0);
    assert(s5_ui_set_lang_mode(S5_LANG_MODE_ZH) == S5_OK);
    assert(strcmp(S5_UI_TR(&m_i18n_ui_svc, "t18.tab"), "测试页") == 0);
    assert(strcmp(S5_API_TR(&bound, "t18.tab"), "测试页") == 0);

    /* 5. KV persistence across simulated reboot & Reset Defaults -> AUTO (+ Keymap label refresh) */
    assert(s5_ui_set_lang_mode(S5_LANG_MODE_EN) == S5_OK);
    assert(s5_ui_cfg_save() > 0);

    s5_ui_shutdown();
    s5_key_shutdown();
    s5_kv_init(0u);
    s5_key_init();
    s5_ui_init();
    assert(s5_ui_register_translations(k_test_i18n_tr, S5_TR_COUNT(k_test_i18n_tr)) == S5_OK);
    assert(s5_key_register_action(&kas) >= 0);
    assert(s5_ui_get_lang_mode() == S5_LANG_MODE_AUTO);
    s5_ui_finalize_boot();
    assert(s5_ui_get_lang_mode() == S5_LANG_MODE_EN);
    assert(s5_ui_get_lang() == S5_LANG_EN);

    /* Find Keymap page after reboot and verify Reset Defaults restores AUTO->ZH and refreshes Keymap label */
    s5_ui_open(S5_UI_PAGE_ROOT);
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* LIST -> L2 Plugins */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L2 -> Config */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);  /* L2 -> Keymap */
    s5_ui_get_rail_view(&rv);
    km_page = rv.active_l2;
    assert(s5_ui_collect_visible_items(km_page, km_ids, 8u) >= 2u);
    assert(strcmp(s5_ui_tr(s5_ui_get_item_spec(km_ids[0])->label), "Quick Action") == 0);

    s5_ui_reset_defaults();
    assert(s5_ui_get_lang_mode() == S5_LANG_MODE_AUTO);
    assert(s5_ui_get_lang() == S5_LANG_ZH); /* SC system restored */
    assert(strcmp(s5_ui_tr(s5_ui_get_item_spec(km_ids[0])->label), "快捷动作") == 0);

    s5_ui_shutdown();
    s5_key_shutdown();
    s5_var_osd_lang_id_mock = S5_OSD_LANG_ID_SC;
    s5_var_osd_ready_flag_mock = 1u;
}

static uint8_t s_geo_l2_tx[64];
static uint32_t s_geo_l2_tx_len = 0u;
static uint32_t s_geo_l2_upd_ev = 0u;
static uint32_t s_geo_l2_upd_arg = 0u;

static int test_geo_l2_hci_tx(void *ctx, const uint8_t *pkt, uint32_t len) {
    (void)ctx;
    if (len <= sizeof(s_geo_l2_tx)) {
        memcpy(s_geo_l2_tx, pkt, len);
        s_geo_l2_tx_len = len;
    }
    return 0;
}

static uint32_t s_geo_l2_cp_ev = 0u;
static uint32_t s_geo_l2_cp_arg = 0xFFFFu;

static void test_geo_l2_on_conn(void *ctx, uint32_t ev, uint32_t arg) {
    (void)ctx;
    if (ev == S5_GATT_EV_CONN_UPDATED) {
        s_geo_l2_upd_ev++;
        s_geo_l2_upd_arg = arg;
    } else if (ev == S5_GATT_EV_CP_RSP) {
        s_geo_l2_cp_ev++;
        s_geo_l2_cp_arg = arg;
    }
}

static void test_geotag_core_and_l2cap(void) {
    /* 1. GPS 16B parser: valid fix, explicit 'V' clear, & malformed rejection */
    uint8_t raw16[16], out16[16];
    GeoFix fix;
    s5_wr_u32le(raw16 + 0u,  1450000000u);
    s5_wr_u32le(raw16 + 4u,  (uint32_t)356812362);
    s5_wr_u32le(raw16 + 8u,  (uint32_t)1397671248);
    s5_wr_u16le(raw16 + 12u, (uint16_t)42);
    raw16[14] = 'A';
    raw16[15] = 0xAAu; /* must normalize to 0 */
    assert(geo_parse_gps16(raw16, 16u, out16, &fix) == 0);
    assert(fix.epoch_sec == 1450000000u && fix.lat_1e7 == 356812362 &&
           fix.lon_1e7 == 1397671248 && fix.alt_m == 42 && out16[14] == 'A' && out16[15] == 0u);

    /* Explicit 'V' clear returns 1 */
    raw16[14] = 'V';
    assert(geo_parse_gps16(raw16, 16u, out16, &fix) == 1);
    raw16[14] = 'X';
    assert(geo_parse_gps16(raw16, 16u, out16, &fix) < 0);
    raw16[14] = 'A';
    assert(geo_parse_gps16(raw16, 15u, out16, &fix) < 0);

    uint8_t bad16[16];
    memset(bad16, 0, sizeof(bad16));
    s5_wr_u32le(bad16 + 0u, 1450000000u);
    bad16[14] = 'A';
    assert(geo_parse_gps16(bad16, 16u, out16, &fix) < 0); /* Null Island */
    memcpy(bad16, raw16, 16u);
    s5_wr_u32le(bad16 + 4u, (uint32_t)900000001);
    assert(geo_parse_gps16(bad16, 16u, out16, &fix) < 0);
    s5_wr_u32le(bad16 + 4u, 0x80000000u);
    assert(geo_parse_gps16(bad16, 16u, out16, &fix) < 0);
    memcpy(bad16, raw16, 16u);
    s5_wr_u32le(bad16 + 8u, (uint32_t)(-1800000001));
    assert(geo_parse_gps16(bad16, 16u, out16, &fix) < 0);
    memcpy(bad16, raw16, 16u);
    s5_wr_u32le(bad16 + 0u, GEO_EPOCH_MAX + 1u);
    assert(geo_parse_gps16(bad16, 16u, out16, &fix) < 0);

    /* 2. Time 10B parser: valid UTC+TZ+DST, negative TZ, leap year, invalid rejection */
    uint8_t t10[10];
    GeoClkDt12 dt;
    int16_t tz = 0;
    uint8_t dst = 0u;
    s5_wr_u16le(t10 + 0u, 2026u);
    t10[2] = 12u; t10[3] = 20u; t10[4] = 9u; t10[5] = 15u; t10[6] = 30u;
    s5_wr_u16le(t10 + 7u, (uint16_t)(int16_t)480);
    t10[9] = 0u;
    assert(geo_parse_time10(t10, 10u, &dt, &tz, &dst) == 0);
    assert(dt.year == 2026u && dt.month == 12u && dt.day == 20u && tz == 480 && dst == 0u);
    s5_wr_u16le(t10 + 0u, 2024u); t10[2] = 2u; t10[3] = 29u;
    s5_wr_u16le(t10 + 7u, (uint16_t)(int16_t)-300); t10[9] = 1u;
    assert(geo_parse_time10(t10, 10u, &dt, &tz, &dst) == 0 && tz == -300 && dst == 1u);
    s5_wr_u16le(t10 + 0u, 2026u); /* non-leap 2026-02-29 */
    assert(geo_parse_time10(t10, 10u, &dt, &tz, &dst) < 0);
    assert(geo_parse_time10(t10, 9u, &dt, &tz, &dst) < 0);

    /* 3. State machine: staging -> uiTSK apply -> status8 -> clear -> unload */
    GeoCoreState gs;
    geo_core_init(&gs);
    s_geo_host_gps_apply_calls = 0u;
    s_geo_host_gps_clear_calls = 0u;
    s_geo_host_gps_valid       = 0u;
    s_geo_host_clk_calls       = 0u;

    /* Rejected while disabled */
    assert(geo_stage_gps16(&gs, raw16, 16u, 1000u) == -7);
    gs.enabled = 1u;
    assert(geo_stage_gps16(&gs, raw16, 16u, 1000u) == 0);
    s5_wr_u16le(t10 + 0u, 2026u); t10[2] = 12u; t10[3] = 20u;
    s5_wr_u16le(t10 + 7u, (uint16_t)(int16_t)480); t10[9] = 0u;
    assert(geo_stage_time10(&gs, t10, 10u) == 0);

    uint32_t did = geo_service_on_ui(&gs, 1000u);
    assert(did == 3u);
    assert(s_geo_host_gps_apply_calls == 1u && s_geo_host_gps_valid == 1u);
    assert(s_geo_host_clk_calls == 1u && s_geo_host_clk_area == 13u && gs.clk_sync_count == 1u);
    assert(gs.has_any_gps_ts == 1u && gs.last_sync_ms == 1000u && gs.last_gps_rtc_ok == 1u);
    assert(gs.has_clk_ts == 1u && gs.last_clk_ms == 1000u && gs.last_clk_rtc_ok == 1u);

    uint8_t st8[8];
    geo_pack_status8(&gs, 11000u, 1u, GEO_CMD_INFO, st8);
    assert(st8[0] == GEO_PROTO_VERSION && (st8[1] & (GEO_ST_F_HAS_FIX | GEO_ST_F_LP_ACTIVE | GEO_ST_F_GPS_EN)));
    assert(st8[3] == 5u); /* (11000 - 1000) / 1000 / 2 == 5 */
    assert(s5_rd_u16le(st8 + 4u) == 1u && s5_rd_u16le(st8 + 6u) == 1u);

    /* Explicit 'V' clears fix AND resets last_sync_ms / has_any_gps_ts */
    raw16[14] = 'V';
    assert(geo_stage_gps16(&gs, raw16, 16u, 12000u) == 1);
    assert((geo_service_on_ui(&gs, 12000u) & 1u) != 0u);
    assert(s_geo_host_gps_clear_calls == 1u && s_geo_host_gps_valid == 0u && gs.has_fix == 0u);
    assert(gs.has_any_gps_ts == 0u && gs.last_sync_ms == 0u && gs.last_gps_rtc_ok == 0u);

    /* Unload clear after re-apply also clears has_any_gps_ts */
    raw16[14] = 'A';
    assert(geo_stage_gps16(&gs, raw16, 16u, 13000u) == 0);
    assert((geo_service_on_ui(&gs, 13000u) & 1u) != 0u);
    assert(gs.has_fix == 1u && gs.has_any_gps_ts == 1u);
    geo_clear_now_on_unload(&gs);
    assert(s_geo_host_gps_valid == 0u && gs.has_fix == 0u && gs.fw_dirty == 0u);
    assert(gs.has_any_gps_ts == 0u && gs.last_sync_ms == 0u);

    /* 3b. Formatters: geo_fmt_u2, geo_fmt_hms, geo_fmt_age, geo_fmt_deg4 */
    {
        char fb[48];
        uint32_t fp = 0u;
        fb[0] = '\0';
        geo_fmt_hms(fb, &fp, sizeof(fb), 8u, 5u, 9u);
        assert(strcmp(fb, "08:05:09") == 0);
        fp = 0u; fb[0] = '\0';
        geo_fmt_age(fb, &fp, sizeof(fb), 45u);
        assert(strcmp(fb, "45s") == 0);
        fp = 0u; fb[0] = '\0';
        geo_fmt_age(fb, &fp, sizeof(fb), 125u);
        assert(strcmp(fb, "2m05s") == 0);
        fp = 0u; fb[0] = '\0';
        geo_fmt_age(fb, &fp, sizeof(fb), 3660u);
        assert(strcmp(fb, "1h01m") == 0);
        fp = 0u; fb[0] = '\0';
        geo_fmt_deg4(fb, &fp, sizeof(fb), -338688197, GEO_LAT_MAX_1E7, 'N', 'S');
        assert(strcmp(fb, "33.8688S") == 0);
        fp = 0u; fb[0] = '\0';
        geo_fmt_deg4(fb, &fp, sizeof(fb), 1214737000, GEO_LON_MAX_1E7, 'E', 'W');
        assert(strcmp(fb, "121.4737E") == 0);
    }

    /* 4. s5_ble_gatt.h L2CAP CID 0x0005 Connection Parameter Update + LE Conn Update Complete */
    static const uint8_t svc[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    static const S5GattCharDef chs[1] = { { 1u, S5_GATT_PROP_READ, 0u, { 16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1 } } };
    S5GattServer g;
    s5_gatt_init(&g, "Luminol-S5", svc, chs, 1u, test_geo_l2_hci_tx, 0, 0, 0, test_geo_l2_on_conn, 0);
    s_geo_l2_tx_len = 0u; s_geo_l2_upd_ev = 0u; s_geo_l2_upd_arg = 0u;
    s_geo_l2_cp_ev = 0u; s_geo_l2_cp_arg = 0xFFFFu;

    /* Reject when disconnected */
    assert(s5_gatt_request_conn_params(&g, 240u, 320u, 3u, 600u) < 0);

    /* Inject LE Connection Complete (handle=0x0040, interval=24 (30ms), latency=0, timeout=72) */
    uint8_t conn_ev[22] = {
        0x04u, 0x3Eu, 19u,
        0x01u, 0x00u, 0x40u, 0x00u, 0x01u, 0x01u,
        0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u,
        24u, 0u, 0u, 0u, 72u, 0u, 0u
    };
    s5_gatt_on_hci_rx(&g, conn_ev, sizeof(conn_ev));
    assert(g.connected == 1u && g.conn_interval == 24u && g.conn_latency == 0u && g.conn_timeout == 72u);

    /* Reject invalid supervision timeout: 4*timeout <= (1+latency)*intv_max -> 4*300=1200 <= 4*320=1280 */
    assert(s5_gatt_request_conn_params(&g, 240u, 320u, 3u, 300u) == -2);

    /* Send Apple-compliant LP L2CAP Connection Parameter Update Request: 300-400ms, latency 3, timeout 6000ms */
    assert(s5_gatt_request_conn_params(&g, 240u, 320u, 3u, 600u) == 0);
    assert(g.conn_param_state == S5_GATT_CP_REQUESTED);
    /* Verify H4 ACL packet: 5B H4 + 4B L2CAP(len=12, cid=0x0005) + 12B SigReq(0x12) = 21B */
    assert(s_geo_l2_tx_len == 21u);
    assert(s_geo_l2_tx[0] == 0x02u && s5_rd_u16le(s_geo_l2_tx + 7u) == 0x0005u);
    assert(s_geo_l2_tx[9] == 0x12u && s5_rd_u16le(s_geo_l2_tx + 13u) == 240u &&
           s5_rd_u16le(s_geo_l2_tx + 15u) == 320u && s5_rd_u16le(s_geo_l2_tx + 17u) == 3u &&
           s5_rd_u16le(s_geo_l2_tx + 19u) == 600u);

    /* Mismatched L2CAP signaling ID MUST be ignored (state stays REQUESTED) */
    uint8_t l2_bad_id[15] = {
        0x02u, 0x40u, 0x20u, 10u, 0u,
        6u, 0u, 0x05u, 0x00u,
        0x13u, (uint8_t)(g.l2cap_sig_id + 7u), 2u, 0u, 0x01u, 0x00u
    };
    s5_gatt_on_hci_rx(&g, l2_bad_id, sizeof(l2_bad_id));
    assert(g.conn_param_state == S5_GATT_CP_REQUESTED);
    assert(s_geo_l2_cp_ev == 0u);

    /* Inject L2CAP Connection Parameter Update Response (0x13, accepted = 0x0000) */
    uint8_t l2_rsp[15] = {
        0x02u, 0x40u, 0x20u, 10u, 0u, /* H4 ACL PB=02, len=10 */
        6u, 0u, 0x05u, 0x00u,         /* L2CAP len=6, CID=0x0005 */
        0x13u, g.l2cap_sig_id, 2u, 0u, 0x00u, 0x00u
    };
    s5_gatt_on_hci_rx(&g, l2_rsp, sizeof(l2_rsp));
    assert(g.conn_param_state == S5_GATT_CP_ACCEPTED);
    assert(s_geo_l2_cp_ev == 1u && s_geo_l2_cp_arg == 0u);

    /* Inject HCI LE Connection Update Complete (0x3E/0x03, interval=312 (390ms), latency=3, timeout=600) */
    uint8_t upd_ev[13] = {
        0x04u, 0x3Eu, 10u,
        0x03u, 0x00u, 0x40u, 0x00u,
        0x38u, 0x01u, /* 312 */
        0x03u, 0x00u, /* 3 */
        0x58u, 0x02u  /* 600 */
    };
    s5_gatt_on_hci_rx(&g, upd_ev, sizeof(upd_ev));
    assert(g.conn_interval == 312u && g.conn_latency == 3u && g.conn_timeout == 600u);
    assert(s_geo_l2_upd_ev == 1u && s_geo_l2_upd_arg == 312u);

    /* Send FAST mode L2CAP request (100-150ms, latency 2, timeout 4000ms) and test REJECTED (0x0001) */
    assert(s5_gatt_request_conn_params(&g, 80u, 120u, 2u, 400u) == 0);
    assert(g.conn_param_state == S5_GATT_CP_REQUESTED);
    uint8_t l2_rej[15] = {
        0x02u, 0x40u, 0x20u, 10u, 0u,
        6u, 0u, 0x05u, 0x00u,
        0x13u, g.l2cap_sig_id, 2u, 0u, 0x01u, 0x00u
    };
    s5_gatt_on_hci_rx(&g, l2_rej, sizeof(l2_rej));
    assert(g.conn_param_state == S5_GATT_CP_REJECTED);
    assert(s_geo_l2_cp_ev == 2u && s_geo_l2_cp_arg == 1u);
}

static int  s_osk_test_ok = -1;
static char s_osk_test_out[64];

static void test_osk_cb(void *ctx, int32_t ok, const char *text) {
    (void)ctx;
    s_osk_test_ok = ok;
    snprintf(s_osk_test_out, sizeof(s_osk_test_out), "%s", text ? text : "");
}

static void mock_shm_push_rx_frame(uint8_t *shm, uint16_t type, int32_t handle,
                                   const void *payload, uint16_t len) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)shm;
    uint8_t *rx_buf = shm + S5_NET_RX_RING_OFF;
    uint32_t cap = hdr->rx_cap;
    S5NetFrameHdr fh = { type, len, handle };
    uint32_t pos = hdr->rx_head;
    for (uint32_t i = 0u; i < sizeof(fh); ++i) {
        rx_buf[pos] = ((const uint8_t *)&fh)[i];
        pos = (pos + 1u) % cap;
    }
    for (uint32_t i = 0u; i < len; ++i) {
        rx_buf[pos] = ((const uint8_t *)payload)[i];
        pos = (pos + 1u) % cap;
    }
    uint32_t pad = ((len + 3u) & ~3u) - len;
    for (uint32_t i = 0u; i < pad; ++i) {
        rx_buf[pos] = 0u;
        pos = (pos + 1u) % cap;
    }
    hdr->rx_head = pos;
}

static int mock_shm_pop_tx_frame(uint8_t *shm, S5NetFrameHdr *out_fh, uint8_t *out_pay, uint32_t pay_cap) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)shm;
    uint8_t *tx_buf = shm + S5_NET_TX_RING_OFF;
    uint32_t cap = hdr->tx_cap;
    if (hdr->tx_head == hdr->tx_tail) return 0;
    uint32_t pos = hdr->tx_tail;
    for (uint32_t i = 0u; i < sizeof(*out_fh); ++i) {
        ((uint8_t *)out_fh)[i] = tx_buf[pos];
        pos = (pos + 1u) % cap;
    }
    for (uint32_t i = 0u; i < out_fh->len; ++i) {
        uint8_t b = tx_buf[pos];
        if (out_pay && i < pay_cap) out_pay[i] = b;
        pos = (pos + 1u) % cap;
    }
    uint32_t pad = ((out_fh->len + 3u) & ~3u) - out_fh->len;
    pos = (pos + pad) % cap;
    hdr->tx_tail = pos;
    return 1;
}

static void test_wifi_ui_osk_and_bench(void) {
    vsd_reset();
    s5_cpu3_host_reset();
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_host_set_shm(s_mock_net_shm);
    s5_net_init();
    s5_kv_init(0u);
    s5_ui_init();
    s5_ui_finalize_boot();

    /* 1. Virtual Keyboard (OSK): navigation, page cycling, backspace, min_len guard, confirm & cancel */
    s_osk_test_ok = -1;
    s_osk_test_out[0] = '\0';
    S5UiOskSpec osk;
    memset(&osk, 0, sizeof(osk));
    osk.title = "CORE.net.enter_pass";
    osk.initial_text = "pass";
    osk.min_len = 6u;
    osk.max_len = 16u;
    osk.on_result = test_osk_cb;
    assert(s5_ui_show_osk(&osk) == 0);
    assert(s5_ui_is_osk_open() == 1);
    assert(s5_ui_is_dialog_open() == 1);

    /* Initial focus is row=1 col=0 ('q'). Press SET -> "passq" (len 5 < min_len 6) */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);
    /* Backspace via DELETE -> "pass" */
    assert(s5_ui_handle_key(S5_UI_KEY_DELETE) == 1);
    /* Switch page abc -> ABC via DISP, move UP to row 0 ('1'), type '1', '2' -> "pass12" */
    assert(s5_ui_handle_key(S5_UI_KEY_DISP) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1); /* '1' */
    /* Attempt confirm too early: move UP -> row 4, col 0 -> move RIGHT x4 to OK (col 4), press SET */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);    /* row 0 -> row 4, col 0 */
    assert(s5_ui_handle_key(S5_UI_KEY_LEFT) == 1);  /* wrap col 0 -> col 4 (OK) */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* len 5 < min_len 6 -> MUST stay open! */
    assert(s5_ui_is_osk_open() == 1 && s_osk_test_ok == -1);
    /* Move DOWN to row 0 (col 8 -> '9'), press SET -> "pass19" (len 6 == min_len 6) */
    assert(s5_ui_handle_key(S5_UI_KEY_DOWN) == 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);   /* '9' */
    /* Confirm via row 4 col 4 */
    assert(s5_ui_handle_key(S5_UI_KEY_UP) == 1);    /* row 0 -> row 4, col = 8/2 = 4 (OK) */
    assert(s5_ui_handle_key(S5_UI_KEY_SET) == 1);
    assert(s5_ui_is_osk_open() == 0 && s_osk_test_ok == 1);
    assert(strcmp(s_osk_test_out, "pass19") == 0);

    /* Cancel via Q_MENU */
    s_osk_test_ok = -1;
    assert(s5_ui_show_osk(&osk) == 0);
    assert(s5_ui_handle_key(S5_UI_KEY_Q_MENU) == 1);
    assert(s5_ui_is_osk_open() == 0 && s_osk_test_ok == 0);

    /* 2. KV Wi-Fi Profile Persistence + Eviction + Reboot Reload */
    assert(s5_wifi_ui_saved_count() == 0u);
    assert(s5_wifi_ui_save_profile("Cafe_2G", "cafepass88", S5_NET_WIFI_SEC_WPA2) >= 0);
    assert(s5_wifi_ui_save_profile("Home_5G", "homepass99", S5_NET_WIFI_SEC_WPA2) >= 0);
    assert(s5_wifi_ui_saved_count() == 2u);
    assert(s5_wifi_ui_get_band_pref() == (int)S5_WIFI_BAND_AUTO);
    assert(s5_wifi_ui_get_perf_mode() == (int)S5_WIFI_PERF_STOCK); /* MUST default to 100% Stock */
    assert(s5_wifi_ui_set_perf_mode((int)S5_WIFI_PERF_FAST) == 0);
    assert(s5_wifi_ui_get_perf_mode() == (int)S5_WIFI_PERF_FAST);
    assert(s5_wifi_ui_set_band_pref((int)S5_WIFI_BAND_5G) == 0);
    assert(s5_wifi_ui_set_auto_connect(1) == 0);
    assert(s5_kv_flush() == S5_KV_OK);

    /* Simulate reboot: re-init KV + UI -> profiles, auto_connect, perf_mode & band_pref MUST survive! */
    s5_ui_shutdown();
    s5_net_shutdown();
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    s5_kv_init(0u);
    s5_ui_init();
    s5_ui_finalize_boot();
    assert(s5_wifi_ui_saved_count() == 2u);
    assert(s5_wifi_ui_find_profile("Home_5G") >= 0);
    assert(s5_wifi_ui_find_profile("Cafe_2G") >= 0);
    assert(s5_wifi_ui_get_auto_connect() == 1);
    assert(s5_wifi_ui_get_perf_mode() == (int)S5_WIFI_PERF_FAST);
    assert(s5_wifi_ui_set_perf_mode((int)S5_WIFI_PERF_STOCK) == 0);
    assert(s5_wifi_ui_get_perf_mode() == (int)S5_WIFI_PERF_STOCK);
    assert(s5_wifi_ui_get_band_pref() == (int)S5_WIFI_BAND_5G);
    assert(s5_wifi_ui_set_band_pref((int)S5_WIFI_BAND_AUTO) == 0);
    assert(s5_wifi_ui_get_band_pref() == (int)S5_WIFI_BAND_AUTO);

    /* 3. Deferred Boot Auto-Connect: waits 1500 ms -> SCAN -> prefers 5 GHz saved AP -> STA connect */
    S5NetShmHdr *hdr = (S5NetShmHdr *)s_mock_net_shm;
    s5_wifi_ui_on_poll_tick(500u);
    assert(s5_net_is_enabled() == 0); /* Still waiting for 1500 ms boot settle */
    s5_wifi_ui_on_poll_tick(1100u);
    assert(s5_net_is_enabled() == 1); /* Auto-connect activated s5_net! */
    hdr->linux_ready = 1u;
    s5_wifi_ui_on_poll_tick(50u);

    S5NetFrameHdr fh;
    uint8_t pay[256];
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_WIFI_CTRL && fh.len == sizeof(S5NetWifiCtrlReq));
    S5NetWifiCtrlReq wreq;
    memcpy(&wreq, pay, sizeof(wreq));
    assert(wreq.mode == S5_NET_WIFI_MODE_SCAN);

    /* Deliver scan results: Cafe_2G (-50 dBm 2.4G) vs Home_5G (-54 dBm 5G) -> Home_5G wins (+10 5G bonus)! */
    S5NetWifiScanResult sres;
    memset(&sres, 0, sizeof(sres));
    sres.count = 3u;
    strcpy(sres.entries[0].ssid, "Random_Strong"); sres.entries[0].rssi = -40; sres.entries[0].band = 5u;
    strcpy(sres.entries[1].ssid, "Cafe_2G");       sres.entries[1].rssi = -50; sres.entries[1].band = 2u;
    strcpy(sres.entries[2].ssid, "Home_5G");       sres.entries[2].rssi = -54; sres.entries[2].band = 5u;
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_WIFI_SCAN_RES, 0, &sres, (uint16_t)sizeof(sres));
    assert(s5_net_poll() > 0);

    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_WIFI_CTRL && fh.len == sizeof(S5NetWifiCtrlReq));
    memcpy(&wreq, pay, sizeof(wreq));
    assert(wreq.mode == S5_NET_WIFI_MODE_STA);
    assert(strcmp(wreq.ssid, "Home_5G") == 0);
    assert(strcmp(wreq.psk, "homepass99") == 0);

    /* Simulate STA connected telemetry */
    hdr->sta_state = S5_NET_STA_CONNECTED;
    hdr->sta_band  = 5u;
    hdr->sta_rssi  = -52;
    strcpy(hdr->sta_ssid, "Home_5G");
    S5NetStaInfo si;
    assert(s5_net_get_sta_info(&si) == S5_NET_OK);
    assert(si.sta_state == S5_NET_STA_CONNECTED && si.sta_band == 5u && si.sta_rssi == -52);
    assert(strcmp(si.sta_ssid, "Home_5G") == 0);

    /* 4. Delete profile & verify decoupled Wi-Fi switch state (switch ON stays ON with 0 saved APs).
     * Note: :2224 throughput benchmark server now lives in netssh.s5p and is tested end-to-end in test_netssh_qemu.py. */
    assert(s5_wifi_ui_delete_profile("Cafe_2G") == 0);
    assert(s5_wifi_ui_delete_profile("Home_5G") == 0);
    assert(s5_wifi_ui_saved_count() == 0u && s5_wifi_ui_find_profile("Cafe_2G") < 0);
    assert(s5_wifi_ui_set_enabled(0) == S5_NET_OK);
    assert(s5_wifi_ui_is_enabled() == 0 && s5_net_is_enabled() == 0);

    /* Turn Wi-Fi switch ON with zero saved profiles: switch MUST stay ON before & after scan */
    assert(s5_wifi_ui_set_enabled(1) == S5_NET_OK);
    assert(s5_wifi_ui_is_enabled() == 1 && s5_net_is_enabled() == 1);
    hdr->linux_ready = 1u;
    s5_wifi_ui_on_poll_tick(50u);
    while (mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay))) {}
    memset(&sres, 0, sizeof(sres));
    sres.count = 0u;
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_WIFI_SCAN_RES, 0, &sres, (uint16_t)sizeof(sres));
    assert(s5_net_poll() > 0);
    s5_wifi_ui_on_poll_tick(50u);
    assert(s5_wifi_ui_is_enabled() == 1 && s5_net_is_enabled() == 1); /* Switch stays ON even with 0 APs */
    assert(s5_wifi_ui_set_enabled(0) == S5_NET_OK);
    assert(s5_wifi_ui_is_enabled() == 0 && s5_net_is_enabled() == 0);

    /* Verify S5SysSvc v5 bridge helpers (used by netssh.s5p): ring log read/clear
     * and Core hardware pairing key auth + epoch tracking. */
    s5_log_set_enabled(1);
    s5_log_clear();
    s5_log_str("netssh_v5_ping\n");
    char lbuf[64];
    uint32_t lseq = 0u;
    uint32_t lgot = s5_log_read_linear(lbuf, (uint32_t)sizeof(lbuf) - 1u, &lseq);
    assert(lgot > 0u && lseq > 0u);
    lbuf[lgot] = '\0';
    assert(strstr(lbuf, "netssh_v5_ping") != 0);
    s5_log_clear();
    s5_log_set_enabled(0);
    assert(s5_auth_verify_secret("custompw", 8u, "custompw", 0) == S5_AUTH_OK);
    assert(s5_auth_verify_secret("wrongpw!", 8u, "custompw", 0) == S5_AUTH_ERR_DENIED);
    assert(s5_auth_verify_secret("custompw", 8u, "custompw", 0) == S5_AUTH_OK);

    s5_ui_shutdown();
    s5_net_shutdown();
}

static uint32_t build_test_s5bd(uint8_t *out, uint32_t cap,
                                const uint8_t *e0_data, uint32_t e0_len, uint16_t e0_flags,
                                const uint8_t *e1_data, uint32_t e1_len) {
    uint16_t cnt = (e1_data && e1_len > 0u) ? 2u : 1u;
    uint32_t dir_sz = (uint32_t)sizeof(S5BundleHeader) + (uint32_t)cnt * (uint32_t)sizeof(S5BundleEntry);
    uint32_t off0 = (dir_sz + 15u) & ~15u;
    uint32_t off1 = (off0 + e0_len + 15u) & ~15u;
    uint32_t total = (cnt == 2u) ? (off1 + e1_len) : (off0 + e0_len);
    assert(total <= cap);
    memset(out, 0, total);

    S5BundleHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic       = S5_BUNDLE_MAGIC;
    hdr.version     = S5_BUNDLE_VERSION;
    hdr.entry_count = cnt;
    hdr.total_size  = total;
    hdr.hdr_crc32   = 0u;

    S5BundleEntry ent[2];
    memset(ent, 0, sizeof(ent));
    strncpy(ent[0].name, "s5netd", sizeof(ent[0].name) - 1u);
    ent[0].type      = S5_BD_TYPE_C3_STAGE2;
    ent[0].flags     = e0_flags;
    ent[0].data_off  = off0;
    ent[0].data_size = e0_len;
    ent[0].crc32     = s5_crc32_fast(e0_data, e0_len);
    ent[0].version   = 0x00010000u;

    if (cnt == 2u) {
        strncpy(ent[1].name, "s5_sae.ko", sizeof(ent[1].name) - 1u);
        ent[1].type      = S5_BD_TYPE_C3_ASSET;
        ent[1].flags     = S5_BD_FLAG_ONDEMAND;
        ent[1].data_off  = off1;
        ent[1].data_size = e1_len;
        ent[1].crc32     = s5_crc32_fast(e1_data, e1_len);
        ent[1].version   = 0x00010000u;
    }

    uint32_t hc = 0xFFFFFFFFu;
    hc = s5_crc32_update(hc, (const uint8_t *)&hdr, (uint32_t)sizeof(hdr));
    hc = s5_crc32_update(hc, (const uint8_t *)ent, (uint32_t)cnt * (uint32_t)sizeof(S5BundleEntry));
    hdr.hdr_crc32 = ~hc;

    memcpy(out, &hdr, sizeof(hdr));
    memcpy(out + sizeof(hdr), ent, (uint32_t)cnt * (uint32_t)sizeof(S5BundleEntry));
    memcpy(out + off0, e0_data, e0_len);
    if (cnt == 2u)
        memcpy(out + off1, e1_data, e1_len);
    return total;
}

static void test_cpu3_bundle_and_hotload(void) {
    assert(S5_C3_ICC_CH == 0xC002u);
    assert(S5_NET_ICC_CH_LINUX == 0xC003u);

    vsd_reset();
    s5_heap_init();
    s5_sched_init();
    s5_cpu3_host_reset();
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_host_set_shm(s_mock_net_shm);
    s5_net_init();

    uint8_t fake_s5netd[256];
    uint8_t fake_sae[192];
    for (uint32_t i = 0u; i < sizeof(fake_s5netd); ++i) fake_s5netd[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    for (uint32_t i = 0u; i < sizeof(fake_sae); ++i)    fake_sae[i]    = (uint8_t)((i * 53u + 29u) & 0xFFu);
    uint32_t crc_s5netd = s5_crc32_fast(fake_s5netd, (uint32_t)sizeof(fake_s5netd));
    uint32_t crc_sae    = s5_crc32_fast(fake_sae, (uint32_t)sizeof(fake_sae));

    uint8_t bundle[2048];
    uint32_t bundle_sz = build_test_s5bd(bundle, (uint32_t)sizeof(bundle),
                                         fake_s5netd, (uint32_t)sizeof(fake_s5netd), S5_BD_FLAG_ONDEMAND,
                                         fake_sae, (uint32_t)sizeof(fake_sae));

    /* Write synthetic A:\S5_DK.BIN = [S5DevKitHeader (32 B)][128 B Core payload][S5BD trailer] */
    uint8_t dk_file[4096];
    memset(dk_file, 0, sizeof(dk_file));
    S5DevKitHeader dk_hdr;
    memset(&dk_hdr, 0, sizeof(dk_hdr));
    dk_hdr.magic        = S5_DK_HDR_MAGIC;
    dk_hdr.abi_major    = S5_DK_ABI_MAJOR;
    dk_hdr.load_addr    = S5_MOD_LOAD_ADDR;
    dk_hdr.entry_addr   = S5_MOD_LOAD_ADDR | 1u;
    dk_hdr.payload_size = 128u;
    memcpy(dk_file, &dk_hdr, sizeof(dk_hdr));
    uint32_t bundle_off = ((uint32_t)sizeof(S5DevKitHeader) + dk_hdr.payload_size + 3u) & ~3u;
    memcpy(dk_file + bundle_off, bundle, bundle_sz);
    assert(s5_file_write_all("A:\\S5_DK.BIN", dk_file, bundle_off + bundle_sz) == S5_OK);

    S5BootstrapEnv env;
    memset(&env, 0, sizeof(env));
    env.magic       = S5_DK_ENV_MAGIC;
    env.abi_major   = S5_DK_ABI_MAJOR;
    env.abi_minor   = S5_DK_ABI_MINOR;
    env.struct_size = (uint32_t)sizeof(env);
    env.drive_idx   = 0u;
    env.mod_size    = dk_hdr.payload_size;
    s5_cpu3_init(&env);

    /* Run deferred probe once -> no AUTOSTART entry, so 0 timers registered & 0 ICC writes */
    v_c3_kicks = 0u;
    v_icc_kicks = 0u;
    (void)s5_sched_tick(10u);
    S5SchedStats sstats;
    s5_sched_get_stats(&sstats);
    assert(sstats.active_timers == 0u && v_c3_kicks == 0u && v_icc_kicks == 0u);

    /* 1. Valid S5BD trailer read from virtual SD A:\S5_DK.BIN + S5Cpu3BootMsg dispatch to 0xC002 */
    volatile uint32_t c3_state[2] = { (uint32_t)S5_C3_ST_IDLE, S5_C3_MAGIC };
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_mock_phys(0x8FC01000u);
    assert(s5_cpu3_is_loader_present() == 1);
    assert(s5_cpu3_get_status() == S5_C3_ST_IDLE);

    uint32_t pa = 0u, sz = 0u, crc = 0u;
    void *alloc = 0;
    assert(s5_cpu3_read_entry_dram("s5_sae.ko", S5_BD_TYPE_C3_ASSET, &pa, &sz, &crc, &alloc) == S5_CPU3_OK);
    assert(pa == 0x8FC01000u && sz == sizeof(fake_sae) && crc == crc_sae && alloc != NULL);
    assert(memcmp(alloc, fake_sae, sizeof(fake_sae)) == 0);
    s5_heap_free(alloc);

    /* Wrong expected_type must not match */
    assert(s5_cpu3_read_entry_dram("s5_sae.ko", S5_BD_TYPE_C3_STAGE2, &pa, &sz, &crc, &alloc) == S5_CPU3_ERR_NOT_FOUND);

    /* Launch Stage-2 s5netd -> verify 16B S5Cpu3BootMsg sent to 0xC002 */
    memset(&v_c3_last_msg, 0, sizeof(v_c3_last_msg));
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_OK);
    assert(v_c3_kicks == 1u);
    assert(v_c3_last_msg.magic == S5_C3_MAGIC);
    assert(v_c3_last_msg.phys_addr == 0x8FC01000u);
    assert(v_c3_last_msg.size == sizeof(fake_s5netd));
    assert(v_c3_last_msg.crc32 == crc_s5netd);
    assert(s5_cpu3_has_stage2_buf() == 1);
    s5_cpu3_release_stage2_buf();
    assert(s5_cpu3_has_stage2_buf() == 0);

    /* 2. Corrupted S5BundleHeader CRC & corrupted Entry payload CRC -> 0 doorbells sent */
    uint8_t bad_bundle[2048];
    memcpy(bad_bundle, bundle, bundle_sz);
    bad_bundle[12] ^= 0x01u; /* flip bit in hdr_crc32 */
    s5_cpu3_host_set_bundle(bad_bundle, bundle_sz);
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BAD_BUNDLE);
    assert(v_c3_kicks == 1u);

    memcpy(bad_bundle, bundle, bundle_sz);
    S5BundleEntry *be0 = (S5BundleEntry *)(bad_bundle + sizeof(S5BundleHeader));
    bad_bundle[be0->data_off + 10u] ^= 0x80u; /* flip 1 bit in s5netd payload */
    s5_cpu3_host_set_bundle(bad_bundle, bundle_sz);
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BAD_BUNDLE);
    assert(v_c3_kicks == 1u);

    /* 3. Out-of-bounds, overlapping, unaligned data_off, & bad phys -> rejected fail-closed */
    /* 3a. Out-of-bounds data_off + data_size > total_size */
    {
        memcpy(bad_bundle, bundle, bundle_sz);
        S5BundleHeader *bh = (S5BundleHeader *)bad_bundle;
        S5BundleEntry  *be = (S5BundleEntry *)(bad_bundle + sizeof(S5BundleHeader));
        be[0].data_size = bh->total_size + 16u;
        bh->hdr_crc32 = 0u;
        uint32_t hc = s5_crc32_update(0xFFFFFFFFu, (const uint8_t *)bh, sizeof(*bh));
        hc = s5_crc32_update(hc, (const uint8_t *)be, bh->entry_count * sizeof(*be));
        bh->hdr_crc32 = ~hc;
        s5_cpu3_host_set_bundle(bad_bundle, bundle_sz);
        assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BAD_BUNDLE);
        assert(v_c3_kicks == 1u);
    }
    /* 3b. Overlapping entry 1 into entry 0 */
    {
        memcpy(bad_bundle, bundle, bundle_sz);
        S5BundleHeader *bh = (S5BundleHeader *)bad_bundle;
        S5BundleEntry  *be = (S5BundleEntry *)(bad_bundle + sizeof(S5BundleHeader));
        be[1].data_off = be[0].data_off + 16u; /* 16B aligned but overlaps entry 0! */
        bh->hdr_crc32 = 0u;
        uint32_t hc = s5_crc32_update(0xFFFFFFFFu, (const uint8_t *)bh, sizeof(*bh));
        hc = s5_crc32_update(hc, (const uint8_t *)be, bh->entry_count * sizeof(*be));
        bh->hdr_crc32 = ~hc;
        s5_cpu3_host_set_bundle(bad_bundle, bundle_sz);
        assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BAD_BUNDLE);
        assert(v_c3_kicks == 1u);
    }
    /* 3c. Unaligned data_off (not 16B aligned) */
    {
        memcpy(bad_bundle, bundle, bundle_sz);
        S5BundleHeader *bh = (S5BundleHeader *)bad_bundle;
        S5BundleEntry  *be = (S5BundleEntry *)(bad_bundle + sizeof(S5BundleHeader));
        be[0].data_off += 4u;
        bh->hdr_crc32 = 0u;
        uint32_t hc = s5_crc32_update(0xFFFFFFFFu, (const uint8_t *)bh, sizeof(*bh));
        hc = s5_crc32_update(hc, (const uint8_t *)be, bh->entry_count * sizeof(*be));
        bh->hdr_crc32 = ~hc;
        s5_cpu3_host_set_bundle(bad_bundle, bundle_sz);
        assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BAD_BUNDLE);
        assert(v_c3_kicks == 1u);
    }
    /* 3c2. Non-NUL-terminated entry name (name[15] != '\0') -> rejected fail-closed */
    {
        memcpy(bad_bundle, bundle, bundle_sz);
        S5BundleHeader *bh = (S5BundleHeader *)bad_bundle;
        S5BundleEntry  *be = (S5BundleEntry *)(bad_bundle + sizeof(S5BundleHeader));
        memset(be[0].name, 'A', sizeof(be[0].name));
        bh->hdr_crc32 = 0u;
        uint32_t hc = s5_crc32_update(0xFFFFFFFFu, (const uint8_t *)bh, sizeof(*bh));
        hc = s5_crc32_update(hc, (const uint8_t *)be, bh->entry_count * sizeof(*be));
        bh->hdr_crc32 = ~hc;
        s5_cpu3_host_set_bundle(bad_bundle, bundle_sz);
        assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BAD_BUNDLE);
        assert(v_c3_kicks == 1u);
    }
    /* 3d. Forbidden phys range (e.g. Linux 47 MiB RAM 0x80200000 or MMIO 0x70000000) */
    s5_cpu3_host_set_bundle(bundle, bundle_sz);
    s5_cpu3_host_set_mock_phys(0x80200000u);
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BAD_PHYS);
    assert(v_c3_kicks == 1u);
    s5_cpu3_host_set_mock_phys(0x8FC01000u);

    /* 4. Missing "C3LD" marker (including legacy "LXNT" present without "C3LD")
     *    -> MUST refuse with S5_NET_ERR_NO_DAEMON and 0 writes to 0xC002 or 0xC003! */
    c3_state[1] = 0u;
    assert(s5_cpu3_is_loader_present() == 0);
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_NO_LOADER);
    assert(v_c3_kicks == 1u);

    s5_net_init();
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = S5_NET_BOOT_MARKER_MAGIC;
    uint32_t prev_icc = v_icc_kicks;
    uint32_t prev_c3  = v_c3_kicks;
    assert(s5_net_set_enabled(1) == S5_NET_ERR_NO_DAEMON);
    assert(v_c3_kicks == prev_c3 && v_icc_kicks == prev_icc);
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = 0u;

    /* 5. Consecutive crash circuit breaker (2 crashes -> 3rd launch refused with -5!) */
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = S5_C3_MAGIC;
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_bundle(bundle, bundle_sz);
    s5_cpu3_host_set_mock_phys(0x8FC01000u);
    v_c3_kicks = 0u;

    /* Launch #1 -> crashes with -11 (SIGSEGV) */
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_OK && v_c3_kicks == 1u);
    c3_state[0] = (uint32_t)(-11);
    /* Launch #2 -> observes failure #1 (< 2), retries -> crashes with -11 again */
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_OK && v_c3_kicks == 2u);
    c3_state[0] = (uint32_t)(-11);
    /* Launch #3 -> observes failure #2 (>= 2) -> breaker tripped, 0 doorbells! */
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BREAKER && v_c3_kicks == 2u);
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_ERR_BREAKER && v_c3_kicks == 2u);
    /* Verify healthy RUNNING resets breaker cleanly */
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING;
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_OK && v_c3_kicks == 2u);
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_OK && v_c3_kicks == 3u);
    s5_cpu3_release_stage2_buf();

    /* 6. End-to-end s5_net_set_enabled(1) with s5ldr active -> stages s5_sae.ko in SHM,
     *    launches s5netd on 0xC002, enables on 0xC003, reclaims DRAM on linux_ready=1,
     *    and disables cleanly on 0xC003! */
    s5_heap_init();
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = S5_C3_MAGIC;
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_mock_phys(0x8FC02000u);
    s5_cpu3_init(&env); /* Read from real virtual SD A:\S5_DK.BIN */
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    v_c3_kicks = 0u;
    v_icc_kicks = 0u;
    v_icc_last_op = 0u;

    assert(s5_net_set_enabled(1) == S5_NET_OK);
    S5NetShmHdr *hdr = (S5NetShmHdr *)s_mock_net_shm;
    assert(hdr->magic == S5_NET_SHM_MAGIC && hdr->rtos_enabled == 1u);
    assert(hdr->asset_sae_phys == 0x8FC02000u && hdr->asset_sae_size == sizeof(fake_sae) && hdr->asset_sae_crc32 == crc_sae);
    assert(v_c3_kicks == 1u && v_c3_last_msg.magic == S5_C3_MAGIC && v_c3_last_msg.size == sizeof(fake_s5netd));
    assert(v_icc_kicks == 1u && v_icc_last_op == S5_NET_ICC_ENABLE);

    /* Both staged buffers (s5_sae.ko + s5netd) are held live in s5_heap until linux_ready=1 */
    S5HeapStats hs;
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 2u);

    /* Simulate s5netd coming online -> s5_net_poll() MUST reclaim BOTH temporary DRAM buffers! */
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING;
    hdr->linux_ready = 1u;
    (void)s5_net_poll();
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u && hs.used_bytes == 0u);
    assert(s5_cpu3_has_stage2_buf() == 0);

    /* Disable cleanly -> sends S5_NET_ICC_DISABLE on 0xC003, 0 extra 0xC002 writes */
    assert(s5_net_set_enabled(0) == S5_NET_OK);
    assert(v_icc_last_op == S5_NET_ICC_DISABLE && v_c3_kicks == 1u);
    assert(s5_net_is_enabled() == 0 && hdr->rtos_enabled == 0u);

    /* 7. S5_BD_FLAG_AUTOSTART deferred timer -> auto-launches as soon as C3LD appears */
    uint8_t auto_bundle[2048];
    uint32_t auto_sz = build_test_s5bd(auto_bundle, (uint32_t)sizeof(auto_bundle),
                                       fake_s5netd, (uint32_t)sizeof(fake_s5netd), S5_BD_FLAG_AUTOSTART,
                                       0, 0u);
    s5_sched_init();
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = 0u; /* CPU3 still booting */
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_bundle(auto_bundle, auto_sz);
    s5_cpu3_host_set_mock_phys(0x8FC03000u);
    v_c3_kicks = 0u;
    s5_cpu3_init(&env);
    (void)s5_sched_tick(10u);  /* Runs probe job -> registers 50ms timer */
    assert(v_c3_kicks == 0u);
    (void)s5_sched_tick(70u);  /* Still booting -> 0 doorbells */
    assert(v_c3_kicks == 0u);
    c3_state[1] = S5_C3_MAGIC; /* CPU3 s5ldr ready! */
    (void)s5_sched_tick(130u); /* Timer fires -> launches Stage-2 and unregisters itself! */
    assert(v_c3_kicks == 1u && v_c3_last_msg.phys_addr == 0x8FC03000u);
    s5_sched_get_stats(&sstats);
    assert(sstats.active_timers == 0u);

    s5_cpu3_shutdown();
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u);

    /* 8. Cold-boot handoff: s5_net_set_enabled(1) before "C3LD" -> 0 premature 0xC003 kicks ->
     *    "C3LD" appears -> s5_net_poll() stages s5_sae.ko, launches s5netd on 0xC002, resets
     *    retry counter -> linux_ready=1 frees buffers, clears asset_sae_*, & resets breaker! */
    s5_heap_init();
    s5_sched_init();
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = S5_C3_MAGIC;
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_mock_phys(0x8FC02000u);
    s5_cpu3_init(&env);
    /* Seed 1 prior crash (-11) and leave c3_state[0] = -11 across cold-boot launch so
     * s5_cpu3_launch_stage2() genuinely observes -11 (consecutive_fail: 0 -> 1), clears
     * stale -11 to IDLE BEFORE ringing 0xC002 (C1), and s5_cpu3_mark_healthy() resets 1 -> 0! */
    v_c3_kicks = 0u;
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_OK && v_c3_kicks == 1u);
    c3_state[0] = (uint32_t)(-11);
    s5_cpu3_release_stage2_buf();
    /* Now simulate cold boot before "C3LD" appears (keeping stale -11 in c3_state[0]!) */
    c3_state[1] = 0u;
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    v_c3_kicks = 0u;
    v_icc_kicks = 0u;
    v_icc_last_op = 0u;

    assert(s5_net_set_enabled(1) == S5_NET_OK);
    assert(v_c3_kicks == 0u && v_icc_kicks == 0u); /* ZERO premature 0xC003 kicks! */
    for (int i = 0; i < 150; ++i) (void)s5_net_poll();
    assert(s5_net_is_enabled() == 1 && v_c3_kicks == 0u && v_icc_kicks == 0u);

    /* "C3LD" appears -> next s5_net_poll() stages s5_sae.ko, launches s5netd on 0xC002,
     * clears stale -11 -> IDLE (C1), resets retry counter, and sends 1 S5_NET_ICC_ENABLE! */
    c3_state[1] = S5_C3_MAGIC;
    (void)s5_net_poll();
    assert((int32_t)c3_state[0] == S5_C3_ST_IDLE); /* C1: stale -11 cleared before 0xC002! */
    assert(v_c3_kicks == 1u && v_c3_last_msg.magic == S5_C3_MAGIC && v_c3_last_msg.size == sizeof(fake_s5netd));
    assert(v_icc_kicks == 1u && v_icc_last_op == S5_NET_ICC_ENABLE);
    assert(hdr->asset_sae_phys == 0x8FC02000u && hdr->asset_sae_size == sizeof(fake_sae) && hdr->asset_sae_crc32 == crc_sae);
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 2u);
    /* Polling again BEFORE CPU3 sets RUNNING must NOT falsely abort on stale -11! */
    assert(s5_net_poll() == 0);
    assert(s5_net_is_enabled() == 1 && s5_cpu3_has_stage2_buf() == 1);

    /* Transition linux_ready 0->1 -> frees both buffers, clears asset_sae_*, resets breaker! */
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING;
    hdr->linux_ready = 1u;
    (void)s5_net_poll();
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u && hs.used_bytes == 0u);
    assert(hdr->asset_sae_phys == 0u && hdr->asset_sae_size == 0u && hdr->asset_sae_crc32 == 0u);
    assert(s5_cpu3_has_stage2_buf() == 0);
    /* Verify breaker was reset (1 -> 0): 1 crash after healthy run must STILL allow relaunch
     * (if mark_healthy() hadn't reset consecutive_fail, -11 would trip 1 -> 2 = BREAKER)! */
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = S5_NET_BOOT_MARKER_MAGIC;
    assert(s5_net_set_enabled(0) == S5_NET_OK);
    assert(*(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) == 0u); /* C1 */
    c3_state[0] = (uint32_t)(-11);
    assert(s5_cpu3_launch_stage2("s5netd") == S5_CPU3_OK && v_c3_kicks == 2u);
    assert((int32_t)c3_state[0] == S5_C3_ST_IDLE);
    s5_cpu3_release_stage2_buf();

    /* 9. s5_net_poll() cold-boot launch failure with valid s5_sae.ko + corrupt s5netd payload:
     *    proves s5_sae.ko allocates sae_stage_buf & populates hdr->asset_sae_* BEFORE s5netd
     *    CRC failure triggers net_clear_sae_hdr + net_free_staged_assets (0 leaks, 0 thrash)! */
    s5_heap_init();
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = 0u;
    s5_cpu3_host_set_state(c3_state);
    memcpy(bad_bundle, bundle, bundle_sz);
    {
        /* Keep S5BD header & s5_sae.ko 100% valid; corrupt ONLY s5netd payload byte */
        S5BundleEntry *be0_bad = (S5BundleEntry *)(bad_bundle + sizeof(S5BundleHeader));
        bad_bundle[be0_bad->data_off + 8u] ^= 0xFFu;
    }
    s5_cpu3_host_set_bundle(bad_bundle, bundle_sz);
    s5_cpu3_host_set_mock_phys(0x8FC02000u);
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    v_c3_kicks = 0u;
    v_icc_kicks = 0u;

    assert(s5_net_set_enabled(1) == S5_NET_OK);
    assert(v_c3_kicks == 0u && v_icc_kicks == 0u);
    c3_state[1] = S5_C3_MAGIC;
    (void)s5_net_poll();
    assert(s5_net_is_enabled() == 0 && hdr->rtos_enabled == 0u);
    assert(hdr->asset_sae_phys == 0u && hdr->asset_sae_size == 0u && hdr->asset_sae_crc32 == 0u);
    assert(v_c3_kicks == 0u && v_icc_kicks == 0u);
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u && hs.used_bytes == 0u);
    /* Polling 50 more times must stay disabled with ZERO SD/ICC thrashing */
    for (int i = 0; i < 50; ++i) assert(s5_net_poll() == 0);
    assert(v_c3_kicks == 0u && v_icc_kicks == 0u);
    /* Direct enable with C3LD present + valid s5_sae.ko + corrupt s5netd returns S5_NET_ERR_IO & frees sae_stage_buf */
    assert(s5_net_set_enabled(1) == S5_NET_ERR_IO);
    assert(s5_net_is_enabled() == 0 && v_c3_kicks == 0u);
    assert(hdr->asset_sae_phys == 0u && hdr->asset_sae_size == 0u && hdr->asset_sae_crc32 == 0u);
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u && hs.used_bytes == 0u);

    /* 10. Mid-session crash (status = -61 while linux_ready = 1):
     *     s5_net_poll() clears linux_ready=0, clears LXNT, powers off MT6630,
     *     notifies closed conns, and subsequent s5_net_set_enabled(1) succeeds! */
    s5_heap_init();
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = S5_C3_MAGIC;
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_mock_phys(0x8FC02000u);
    s5_cpu3_init(&env);
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    v_c3_kicks = 0u;
    v_icc_kicks = 0u;

    assert(s5_net_set_enabled(1) == S5_NET_OK);
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING;
    hdr->linux_ready = 1u;
    hdr->wifi_up = 1u;
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = S5_NET_BOOT_MARKER_MAGIC;
    (void)s5_net_poll();

    /* Open an active TCP conn and turn on MT6630 via WIFI_CTRL */
    s_net_test_closed = 0;
    int crash_cid = s5_net_tcp_connect(0x0136A8C0u, 8080u, net_test_event, 0);
    assert(crash_cid >= (int)S5_NET_OUTBOUND_BASE);
    S5NetWifiCtrlReq scan_req;
    memset(&scan_req, 0, sizeof(scan_req));
    scan_req.mode = S5_NET_WIFI_MODE_SCAN;
    assert(s5_net_wifi_ctrl(&scan_req) == S5_NET_OK);

    /* Simulate sudden CPU3 s5netd crash (status = -61 while linux_ready == 1)! */
    c3_state[0] = (uint32_t)(-61);
    assert(s5_net_poll() == 0);
    assert(hdr->linux_ready == 0u && hdr->rtos_enabled == 0u && hdr->wifi_up == 0u);
    assert(*(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) == 0u);
    assert(s5_net_is_enabled() == 0);
    assert(s_net_test_closed == 1);
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u);

    /* Verify H4 guard: RUNNING with linux_ready=0 returns S5_NET_ERR_BUSY */
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING;
    assert(s5_net_set_enabled(1) == S5_NET_ERR_BUSY);
    /* Now restore crash status (-61) -> subsequent s5_net_set_enabled(1) recovers,
     * clears stale -61 to IDLE before ringing 0xC002 (C1), and survives s5_net_poll()
     * BEFORE CPU3 sets RUNNING & linux_ready=1! */
    c3_state[0] = (uint32_t)(-61);
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    assert(s5_net_is_enabled() == 1 && v_c3_kicks == 2u);
    assert((int32_t)c3_state[0] == S5_C3_ST_IDLE);
    assert(s5_net_poll() == 0);
    assert(s5_net_is_enabled() == 1 && s5_cpu3_has_stage2_buf() == 1);
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING;
    hdr->linux_ready = 1u;
    (void)s5_net_poll();
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u);

    /* 11. Warm-boot s5_net_shutdown_poweroff() clears 0x87A00FFC ("LXNT") */
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = S5_NET_BOOT_MARKER_MAGIC;
    s5_net_shutdown_poweroff();
    assert(s5_net_is_enabled() == 0 && hdr->rtos_enabled == 0u);
    assert(*(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) == 0u);
    /* Also verify when s5netd wasn't launched in this session but C3LD is present */
    *(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) = S5_NET_BOOT_MARKER_MAGIC;
    s5_net_shutdown_poweroff();
    assert(*(volatile uint32_t *)(s_mock_net_shm + S5_NET_BOOT_MARKER_OFF) == 0u);

    /* 12. AUTOSTART timer + s5_net_poll() concurrent launch:
     *     no double-launch and no stage2_buf UAF in either arrival order! */
    uint8_t auto_both[2048];
    uint32_t auto_both_sz = build_test_s5bd(auto_both, (uint32_t)sizeof(auto_both),
                                            fake_s5netd, (uint32_t)sizeof(fake_s5netd), S5_BD_FLAG_AUTOSTART,
                                            fake_sae, (uint32_t)sizeof(fake_sae));
    /* 12a. AUTOSTART launches first while status is still IDLE, then s5_net_poll() runs */
    s5_heap_init();
    s5_sched_init();
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = 0u;
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_bundle(auto_both, auto_both_sz);
    s5_cpu3_host_set_mock_phys(0x8FC04000u);
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    v_c3_kicks = 0u;
    v_icc_kicks = 0u;
    s5_cpu3_init(&env);
    (void)s5_sched_tick(10u); /* probe arms 50 ms autostart timer */
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    assert(v_c3_kicks == 0u && v_icc_kicks == 0u);
    c3_state[1] = S5_C3_MAGIC;
    (void)s5_sched_tick(70u); /* AUTOSTART fires -> 1 doorbell, stage2_buf live, status still IDLE */
    assert(v_c3_kicks == 1u && s5_cpu3_has_stage2_buf() == 1);
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 1u);
    /* Now s5_net_poll() also runs before CPU3 transitions IDLE -> RUNNING:
     * MUST NOT free stage2_buf or send a 2nd 0xC002 doorbell, and MUST clear autostart_launched! */
    (void)s5_net_poll();
    assert(v_c3_kicks == 1u && v_icc_kicks == 1u && s5_cpu3_has_stage2_buf() == 1);
    assert(s5_cpu3_was_autostart_launched() == 0);
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 2u); /* stage2_buf (preserved!) + sae_stage_buf */
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING;
    hdr->linux_ready = 1u;
    (void)s5_net_poll();
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u);
    assert(s5_net_set_enabled(0) == S5_NET_OK);

    /* 12b. Reverse order: s5_net_poll() launches first while AUTOSTART timer is armed ->
     *      autostart timer is cancelled immediately, so subsequent ticks send 0 extra doorbells! */
    s5_heap_init();
    s5_sched_init();
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = 0u;
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_bundle(auto_both, auto_both_sz);
    s5_cpu3_host_set_mock_phys(0x8FC05000u);
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    v_c3_kicks = 0u;
    v_icc_kicks = 0u;
    s5_cpu3_init(&env);
    (void)s5_sched_tick(10u); /* probe arms 50 ms autostart timer */
    s5_sched_get_stats(&sstats);
    assert(sstats.active_timers == 1u);
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    c3_state[1] = S5_C3_MAGIC;
    (void)s5_net_poll(); /* s5_net_poll() launches first & cancels autostart timer! */
    assert(v_c3_kicks == 1u && v_icc_kicks == 1u);
    s5_sched_get_stats(&sstats);
    assert(sstats.active_timers == 0u);
    (void)s5_sched_tick(70u);
    (void)s5_sched_tick(130u);
    assert(v_c3_kicks == 1u); /* ZERO double-launch! */
    assert(s5_net_set_enabled(0) == S5_NET_OK);

    /* 12c. M3: AUTOSTART launches s5netd and reaches RUNNING (linux_ready still 0) BEFORE
     *      s5_net_set_enabled(1) -> must SUCCEED (not BUSY), send 0xC003 ENABLE, and clear
     *      autostart_launched so a later dying RUNNING session still returns S5_NET_ERR_BUSY! */
    s5_heap_init();
    s5_sched_init();
    s5_cpu3_host_reset();
    c3_state[0] = (uint32_t)S5_C3_ST_IDLE;
    c3_state[1] = 0u;
    s5_cpu3_host_set_state(c3_state);
    s5_cpu3_host_set_bundle(auto_both, auto_both_sz);
    s5_cpu3_host_set_mock_phys(0x8FC06000u);
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    v_c3_kicks = 0u;
    v_icc_kicks = 0u;
    v_icc_last_op = 0u;
    s5_cpu3_init(&env);
    (void)s5_sched_tick(10u);
    c3_state[1] = S5_C3_MAGIC;
    (void)s5_sched_tick(70u); /* AUTOSTART launches s5netd */
    assert(v_c3_kicks == 1u && s5_cpu3_was_autostart_launched() == 1);
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING; /* s5netd running, awaiting 0xC003 ENABLE */
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    assert(v_c3_kicks == 1u && v_icc_kicks == 1u && v_icc_last_op == S5_NET_ICC_ENABLE);
    assert(s5_cpu3_was_autostart_launched() == 0);
    hdr->linux_ready = 1u;
    (void)s5_net_poll();
    assert(s5_net_set_enabled(0) == S5_NET_OK);
    /* Subsequent dying session (RUNNING with linux_ready=0) MUST return S5_NET_ERR_BUSY */
    hdr->linux_ready = 0u;
    c3_state[0] = (uint32_t)S5_C3_ST_RUNNING;
    assert(s5_net_set_enabled(1) == S5_NET_ERR_BUSY);

    s5_cpu3_shutdown();
    s5_heap_get_stats(&hs);
    assert(hs.alloc_count == 0u);
    s5_cpu3_host_reset();
}

typedef struct {
    char     out[128];
    uint32_t out_len;
    int      done;
    int32_t  rc;
    uint32_t last_seq;
} MockC3ExecRec;

static void mock_c3_exec_cb(void *ctx, uint32_t seq, int is_done, int32_t exit_code,
                            const uint8_t *data, uint32_t len) {
    MockC3ExecRec *r = (MockC3ExecRec *)ctx;
    r->last_seq = seq;
    if (data && len > 0u) {
        uint32_t room = (r->out_len + 1u < sizeof(r->out)) ? ((uint32_t)sizeof(r->out) - 1u - r->out_len) : 0u;
        uint32_t cp = (len < room) ? len : room;
        if (cp > 0u) {
            memcpy(r->out + r->out_len, data, cp);
            r->out_len += cp;
            r->out[r->out_len] = '\0';
        }
    }
    if (is_done) {
        r->done = 1;
        r->rc   = exit_code;
    }
}

static void test_c3_exec_bridge(void) {
    s5_net_shutdown();
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    MockC3ExecRec rec;
    memset(&rec, 0, sizeof(rec));
    uint32_t seq = 0u;

    /* Disabled guard */
    assert(s5_net_c3_exec("echo hi", mock_c3_exec_cb, &rec, &seq) == S5_NET_ERR_DISABLED);

    assert(s5_net_set_enabled(1) == S5_NET_OK);
    S5NetShmHdr *hdr = (S5NetShmHdr *)s_mock_net_shm;
    hdr->linux_ready = 1u;

    /* Invalid arg guards */
    assert(s5_net_c3_exec("", mock_c3_exec_cb, &rec, &seq) == S5_NET_ERR_INVAL);
    assert(s5_net_c3_exec("echo hi", 0, &rec, &seq) == S5_NET_ERR_INVAL);

    /* Submit command -> verify TX frame & single-slot BUSY guard */
    assert(s5_net_c3_exec("echo hi", mock_c3_exec_cb, &rec, &seq) == S5_NET_OK && seq != 0u);
    assert(s5_net_c3_exec("echo dup", mock_c3_exec_cb, &rec, 0) == S5_NET_ERR_BUSY);

    S5NetFrameHdr fh;
    uint8_t pay[64];
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_C3_EXEC_REQ && fh.handle == (int32_t)seq && fh.len == 7u);
    assert(memcmp(pay, "echo hi", 7u) == 0);

    /* Stale seq chunk MUST be ignored; matching seq output + done delivered cleanly */
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_C3_EXEC_OUT, (int32_t)(seq + 99u), "BAD", 3u);
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_C3_EXEC_OUT, (int32_t)seq, "hi\n", 3u);
    int32_t rc_done = 7;
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_C3_EXEC_DONE, (int32_t)seq, &rc_done, 4u);
    assert(s5_net_poll() > 0);
    assert(rec.done == 1 && rec.rc == 7 && strcmp(rec.out, "hi\n") == 0);

    /* Slot is free again -> start new cmd & abort cleanly */
    uint32_t seq2 = 0u;
    assert(s5_net_c3_exec("sleep 10", mock_c3_exec_cb, &rec, &seq2) == S5_NET_OK && seq2 != seq);
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_C3_EXEC_REQ);
    s5_net_c3_exec_abort(seq2);
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_C3_EXEC_ABORT && fh.handle == (int32_t)seq2);
    /* Slot immediately reusable after abort */
    uint32_t seq3 = 0u;
    assert(s5_net_c3_exec("id", mock_c3_exec_cb, &rec, &seq3) == S5_NET_OK);

    assert(s5_net_set_enabled(0) == S5_NET_OK);
    s5_net_shutdown();
}

static uint32_t s_rx_phys_done_cnt = 0u;
static int32_t  s_rx_phys_done_rc  = 0;
static void mock_rx_phys_ev_cb(void *ctx, int32_t cid, uint32_t ev, const uint8_t *data, uint32_t len) {
    (void)ctx; (void)cid;
    if (ev == S5_NET_EV_RECV_PHYS_DONE && data && len >= (uint32_t)sizeof(S5NetRecvPhysDone)) {
        S5NetRecvPhysDone d;
        memcpy(&d, data, sizeof(d));
        s_rx_phys_done_cnt++;
        s_rx_phys_done_rc = d.bytes_or_err;
    }
}

static void test_review_hardening_guards(void) {
    /* 1. Red Line #2: MC801E.UPD MUST be blocked case-insensitively with trailing space/dot trim,
     *    while A:\S5_DK.BIN and A:\MC801.UPD remain writable! */
    uint32_t fd = 0u;
    assert(s5_file_stream_open("A:\\MC801E.UPD", 0, &fd) == S5_ERR_INVAL);
    assert(s5_file_stream_open("A:MC801E.UPD", 0, &fd) == S5_ERR_INVAL);
    assert(s5_file_stream_open("b:/mc801e.upd ", 0, &fd) == S5_ERR_INVAL);
    assert(s5_file_stream_open("A:\\SUB\\mc801E.upd.", 0, &fd) == S5_ERR_INVAL);
    assert(s5_file_stream_open("A:\\MC801E  .UPD", 0, &fd) == S5_ERR_INVAL);
    assert(s5_file_stream_open("A:\\S5_DK.BIN", 0, &fd) == S5_OK);
    s5_file_stream_close(fd);
    assert(s5_file_stream_open("A:\\MC801.UPD", 0, &fd) == S5_OK);
    s5_file_stream_close(fd);

    /* 1b. Locked log clear */
    s5_log_set_enabled(1);
    s5_log_str("hardening-log-sentinel");
    s5_log_clear();
    {
        char lbuf[64];
        uint32_t seq = 0u;
        assert(s5_log_read_linear(lbuf, sizeof(lbuf), &seq) == 0u);
    }
    s5_log_set_enabled(0);

    /* 2. Zero-copy RECV_PHYS: require 64B alignment + s5_heap-only write bounds + token match + BUSY guard */
    s5_net_shutdown();
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_init();
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)s_mock_net_shm;
    hdr->linux_ready = 1u;

    s_rx_phys_done_cnt = 0u;
    s_rx_phys_done_rc  = 0;
    int32_t cid = s5_net_tcp_connect(0x0100007Fu, 2224u, mock_rx_phys_ev_cb, 0);
    assert(cid >= 0);
    S5NetFrameHdr fh;
    uint8_t pay[64];
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);

    S5NetRecvPhysDesc rd;
    memset(&rd, 0, sizeof(rd));
    rd.phys_addr = 0x10000020u; /* 32B-aligned, NOT 64B-aligned -> MUST reject! */
    rd.max_len   = 4096u;
    rd.token     = 1u;
    assert(s5_net_recv_phys(cid, &rd) == S5_NET_ERR_INVAL);

    rd.phys_addr = 0x0F000000u; /* 20_osdover read-only region -> MUST reject! */
    assert(s5_net_recv_phys(cid, &rd) == S5_NET_ERR_INVAL);

    rd.phys_addr = 0x08AB6380u; /* RTOS kernel RAM outside s5_heap -> MUST reject! */
    assert(s5_net_recv_phys(cid, &rd) == S5_NET_ERR_INVAL);

    rd.phys_addr = 0x07B00000u; /* 64B-aligned inside s5_heap PB3 -> OK */
    assert(s5_net_recv_phys(cid, &rd) == S5_NET_OK);
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_RECV_PHYS && fh.handle == cid);

    /* Overlapping RECV_PHYS on same conn MUST return BUSY */
    rd.token = 2u;
    assert(s5_net_recv_phys(cid, &rd) == S5_NET_ERR_BUSY);

    /* Stale/mismatched token RECV_PHYS_DONE MUST be ignored and NOT free active slot */
    S5NetRecvPhysDone stale_done = { 99u, 512 };
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_RECV_PHYS_DONE, cid, &stale_done, (uint16_t)sizeof(stale_done));
    assert(s5_net_poll() > 0);
    assert(s_rx_phys_done_cnt == 0u);
    assert(s5_net_recv_phys(cid, &rd) == S5_NET_ERR_BUSY);

    /* Matching RECV_PHYS_DONE -> clears in-flight state and invokes callback */
    S5NetRecvPhysDone done = { 1u, 1024 };
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_RECV_PHYS_DONE, cid, &done, (uint16_t)sizeof(done));
    assert(s5_net_poll() > 0);
    assert(s_rx_phys_done_cnt == 1u && s_rx_phys_done_rc == 1024);

    /* Slot is free again -> next RECV_PHYS succeeds */
    assert(s5_net_recv_phys(cid, &rd) == S5_NET_OK);
    assert(s5_net_tcp_close(cid) == S5_NET_OK);
    assert(s5_net_set_enabled(0) == S5_NET_OK);
    s5_net_shutdown();
}

static uint32_t s_budp_ev_opened = 0u;
static uint32_t s_budp_ev_tx_done = 0u;
static uint32_t s_budp_ev_rx_done = 0u;
static uint32_t s_budp_ev_closed = 0u;
static S5NetBudpDone s_budp_last_done;

static void mock_budp_cb(void *ctx, int32_t budp_id, uint32_t ev_type, const S5NetBudpDone *done) {
    (void)ctx;
    (void)budp_id;
    if (ev_type == S5_NET_EV_BUDP_OPENED) s_budp_ev_opened++;
    else if (ev_type == S5_NET_EV_BUDP_TX_DONE) {
        s_budp_ev_tx_done++;
        if (done) s_budp_last_done = *done;
    } else if (ev_type == S5_NET_EV_BUDP_RX_DONE) {
        s_budp_ev_rx_done++;
        if (done) s_budp_last_done = *done;
    } else if (ev_type == S5_NET_EV_BUDP_CLOSED) {
        s_budp_ev_closed++;
    }
}

static void test_budp_api_and_perf_mode(void) {
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_host_set_shm(s_mock_net_shm);
    s5_net_init();
    s5_net_host_set_shm(s_mock_net_shm);
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    S5NetShmHdr *hdr = (S5NetShmHdr *)s_mock_net_shm;
    hdr->linux_ready = 1u;

    /* 1. Verify unified S5_NET_WIFI_MODE_PERF control frame */
    S5NetWifiCtrlReq wreq;
    memset(&wreq, 0, sizeof(wreq));
    wreq.mode  = S5_NET_WIFI_MODE_PERF;
    wreq.flags = S5_NET_WIFI_F_HIGH_SPEED;
    assert(s5_net_wifi_ctrl(&wreq) == S5_NET_OK);
    S5NetFrameHdr fh;
    uint8_t pay[256];
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_WIFI_CTRL && fh.len == sizeof(S5NetWifiCtrlReq));
    S5NetWifiCtrlReq got_wreq;
    memcpy(&got_wreq, pay, sizeof(got_wreq));
    assert(got_wreq.mode == S5_NET_WIFI_MODE_PERF && (got_wreq.flags & S5_NET_WIFI_F_HIGH_SPEED));

    /* 2. Open up to S5_NET_MAX_BUDP channels; 3rd MUST return FULL */
    s_budp_ev_opened = s_budp_ev_tx_done = s_budp_ev_rx_done = s_budp_ev_closed = 0u;
    memset(&s_budp_last_done, 0, sizeof(s_budp_last_done));
    int32_t b0 = s5_net_budp_open(0u, S5_NET_BUDP_F_AC_VI | S5_NET_BUDP_F_REUSEADDR, mock_budp_cb, 0);
    int32_t b1 = s5_net_budp_open(5500u, S5_NET_BUDP_F_REUSEADDR, mock_budp_cb, 0);
    assert(b0 >= 0 && b1 >= 0 && b0 != b1);
    assert(s5_net_budp_open(0u, 0u, mock_budp_cb, 0) == S5_NET_ERR_FULL);
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_BUDP_OPEN && fh.handle == b0);
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_BUDP_OPEN && fh.handle == b1);

    /* Deliver OPEN_ACK -> triggers OPENED callback & records bound port */
    S5NetUdpAck ack = { 0, 41234u, 0u };
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_BUDP_OPEN_ACK, b0, &ack, (uint16_t)sizeof(ack));
    assert(s5_net_poll() > 0);
    assert(s_budp_ev_opened == 1u);
    assert(s5_net_budp_get_port(b0) == 41234u);

    /* 3. Strict alignment, whitelist & bounds guards */
    S5NetBudpXfer x;
    memset(&x, 0, sizeof(x));
    x.phys_addr    = 0x07B00020u; /* 32B aligned, NOT 64B -> RX MUST reject, TX OK */
    x.len          = 65536u;
    x.peer_ipv4_be = 0x2D01A8C0u; /* 192.168.1.45 */
    x.peer_port    = 9000u;
    x.token        = 101u;
    assert(s5_net_budp_recv_phys(b0, &x) == S5_NET_ERR_INVAL);

    x.phys_addr = 0x0F000000u; /* 20_osdover -> MUST reject both TX and RX! */
    assert(s5_net_budp_send_phys(b0, &x) == S5_NET_ERR_INVAL);
    assert(s5_net_budp_recv_phys(b0, &x) == S5_NET_ERR_INVAL);

    x.phys_addr = 0x07B00000u;
    x.len       = S5_NET_BUDP_MAX_LEN + 1u; /* > 1 MiB -> MUST reject */
    assert(s5_net_budp_send_phys(b0, &x) == S5_NET_ERR_INVAL);

    x.len = 262144u;
    x.peer_port = 0u; /* TX requires peer_port */
    assert(s5_net_budp_send_phys(b0, &x) == S5_NET_ERR_INVAL);

    /* 4. Valid BUDP TX + busy guard + stale token ignore + TX_DONE callback */
    x.peer_port = 9000u;
    assert(s5_net_budp_send_phys(b0, &x) == S5_NET_OK);
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_BUDP_TX && fh.handle == b0 && fh.len == sizeof(S5NetBudpXfer));
    S5NetBudpXfer got_x;
    memcpy(&got_x, pay, sizeof(got_x));
    assert(got_x.phys_addr == 0x87B00000u && got_x.len == 262144u && got_x.token == 101u);

    /* Overlapping TX/RX while active MUST return BUSY */
    x.token = 102u;
    assert(s5_net_budp_send_phys(b0, &x) == S5_NET_ERR_BUSY);
    assert(s5_net_budp_recv_phys(b0, &x) == S5_NET_ERR_BUSY);

    /* Stale token MUST be ignored */
    S5NetBudpDone done;
    memset(&done, 0, sizeof(done));
    done.token        = 999u;
    done.bytes_or_err = 262144;
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_BUDP_TX_DONE, b0, &done, (uint16_t)sizeof(done));
    assert(s5_net_poll() > 0);
    assert(s_budp_ev_tx_done == 0u);

    /* Matching TX_DONE completes transfer and unlocks slot */
    done.token        = 101u;
    done.bytes_or_err = 262144;
    done.elapsed_ms   = 30u;
    done.rtx_pkts     = 0u;
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_BUDP_TX_DONE, b0, &done, (uint16_t)sizeof(done));
    assert(s5_net_poll() > 0);
    assert(s_budp_ev_tx_done == 1u && s_budp_last_done.bytes_or_err == 262144 && s_budp_last_done.elapsed_ms == 30u);

    /* 5. Valid BUDP RX (64B-aligned) + RX_DONE callback + close */
    x.token        = 102u;
    x.peer_ipv4_be = 0u;
    x.peer_port    = 0u;
    assert(s5_net_budp_recv_phys(b0, &x) == S5_NET_OK);
    assert(mock_shm_pop_tx_frame(s_mock_net_shm, &fh, pay, sizeof(pay)) == 1);
    assert(fh.type == S5_NET_MSG_BUDP_RX && fh.handle == b0);
    done.token        = 102u;
    done.bytes_or_err = 262144;
    done.elapsed_ms   = 31u;
    done.peer_ipv4_be = 0x2D01A8C0u;
    done.peer_port    = 50123u;
    mock_shm_push_rx_frame(s_mock_net_shm, S5_NET_MSG_BUDP_RX_DONE, b0, &done, (uint16_t)sizeof(done));
    assert(s5_net_poll() > 0);
    assert(s_budp_ev_rx_done == 1u && s_budp_last_done.peer_port == 50123u);

    assert(s5_net_budp_close(b0) == S5_NET_OK);
    assert(s5_net_budp_close(b1) == S5_NET_OK);
    assert(s5_net_budp_get_port(b0) == 0u);
    assert(s5_net_set_enabled(0) == S5_NET_OK);
    s5_net_shutdown();
}

/* ============================================================================
 * Test: S5_SVC_BT Exclusive Lease & Core S5_SVC_BLEBUS Multi-Plugin Router
 * ============================================================================ */

static uint32_t s_bb_gps_cnt = 0u, s_bb_time_cnt = 0u, s_bb_link_cnt = 0u;
static uint32_t s_bb_last_link_ev = 0u;

static void bb_gps_rx(void *ctx, uint8_t ep, uint8_t seq, uint8_t fl, const uint8_t *d, uint16_t n) {
    (void)ctx; (void)ep; (void)seq; (void)fl; (void)d;
    if (n == 16u) s_bb_gps_cnt++;
}
static void bb_time_rx(void *ctx, uint8_t ep, uint8_t seq, uint8_t fl, const uint8_t *d, uint16_t n) {
    (void)ctx; (void)ep; (void)seq; (void)fl; (void)d;
    if (n == 10u) s_bb_time_cnt++;
}
static void bb_link_cb(void *ctx, uint32_t ev, uint32_t arg) {
    (void)ctx; (void)arg;
    s_bb_link_cnt++;
    s_bb_last_link_ev = ev;
}

static uint8_t  s_bb_gal_started = 0u, s_bb_gal_ap_up = 0u, s_bb_gal_ch = 0u;
static uint32_t s_bb_gal_ip = 0u;
static int bb_mock_gal_start(uint8_t band, uint8_t hs) {
    (void)hs;
    s_bb_gal_started = 1u;
    s_bb_gal_ch = (band == 2u) ? 6u : 36u;
    return 0;
}
static int bb_mock_gal_stop(uint8_t stop_svc) {
    if (stop_svc) s_bb_gal_started = 0u;
    s_bb_gal_ap_up = 0u; s_bb_gal_ch = 0u;
    return 0;
}
static int bb_mock_gal_info(S5GaliosWifiInfo *out) {
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    if (s_bb_gal_started) { out->flags |= S5_GAL_WIFI_F_RUNNING; out->tcp_port = 5588u; }
    if (s_bb_gal_ch != 0u) {
        out->flags |= S5_GAL_WIFI_F_AP_ACTIVE;
        out->channel = s_bb_gal_ch;
        out->band = (s_bb_gal_ch == 6u) ? 2u : 5u;
        strcpy(out->ssid, "Luminol-S5-TEST");
        strcpy(out->psk,  "ABCDEFGH23");
    }
    if (s_bb_gal_ap_up && s_bb_gal_ip != 0u) {
        out->flags |= S5_GAL_WIFI_F_WIFI_UP;
        out->ipv4_be = s_bb_gal_ip;
    }
    return 0;
}

static void bb_drain_tx_ring(S5NetShmHdr *hdr, uint8_t *last_att, uint32_t *last_att_len,
                             uint32_t *out_wifi_ctrl_cnt, uint32_t *out_bt_ctrl_cnt) {
    uint8_t *tx = s_mock_net_shm + S5_NET_TX_RING_OFF;
    uint32_t cap = hdr->tx_cap;
    while (hdr->tx_tail != hdr->tx_head) {
        S5NetFrameHdr fh;
        uint32_t pos = hdr->tx_tail;
        for (uint32_t i = 0u; i < sizeof(fh); ++i)
            ((uint8_t *)&fh)[i] = tx[(pos + i) % cap];
        pos = (pos + (uint32_t)sizeof(fh)) % cap;
        uint8_t buf[300];
        uint32_t cl = (fh.len < sizeof(buf)) ? fh.len : (uint32_t)sizeof(buf);
        for (uint32_t i = 0u; i < cl; ++i) buf[i] = tx[(pos + i) % cap];
        uint32_t adv = (fh.len + 3u) & ~3u;
        hdr->tx_tail = (pos + adv) % cap;
        if (fh.type == S5_NET_MSG_WIFI_CTRL && out_wifi_ctrl_cnt) (*out_wifi_ctrl_cnt)++;
        if (fh.type == S5_NET_MSG_BT_CTRL && out_bt_ctrl_cnt) (*out_bt_ctrl_cnt)++;
        if (fh.type == S5_NET_MSG_BT_HCI_TX && cl >= 12u && buf[0] == 0x02u &&
            (buf[9] == 0x1Bu || buf[9] == S5_ATT_OP_READ_RSP)) {
            uint32_t plen = cl - 9u;
            if (last_att && last_att_len) {
                memcpy(last_att, buf + 9u, plen);
                *last_att_len = plen;
            }
        }
    }
}

static void bb_inject_mtu_req(uint16_t handle, uint16_t mtu) {
    uint8_t pkt[12] = {
        0x02u,
        (uint8_t)(handle & 0xFFu),
        (uint8_t)(((handle >> 8) & 0x0Fu) | 0x20u),
        0x07u, 0x00u, /* acl_len = 4 + 3 */
        0x03u, 0x00u, /* l2_len = 3 */
        0x04u, 0x00u, /* CID ATT */
        S5_ATT_OP_MTU_REQ,
        (uint8_t)(mtu & 0xFFu),
        (uint8_t)((mtu >> 8) & 0xFFu),
    };
    s5_ble_bus_test_inject_hci(pkt, (uint32_t)sizeof(pkt));
}

static void bb_inject_att_write(uint16_t handle, uint16_t attr_hnd, const uint8_t *pay, uint16_t plen) {
    uint8_t pkt[260];
    uint16_t att_len = (uint16_t)(3u + plen);
    uint16_t acl_len = (uint16_t)(4u + att_len);
    pkt[0] = 0x02u;
    pkt[1] = (uint8_t)(handle & 0xFFu);
    pkt[2] = (uint8_t)(((handle >> 8) & 0x0Fu) | 0x20u); /* PB=10 start */
    pkt[3] = (uint8_t)(acl_len & 0xFFu);
    pkt[4] = (uint8_t)((acl_len >> 8) & 0xFFu);
    pkt[5] = (uint8_t)(att_len & 0xFFu);
    pkt[6] = (uint8_t)((att_len >> 8) & 0xFFu);
    pkt[7] = 0x04u; pkt[8] = 0x00u; /* CID 0x0004 ATT */
    pkt[9] = S5_ATT_OP_WRITE_CMD;
    pkt[10] = (uint8_t)(attr_hnd & 0xFFu);
    pkt[11] = (uint8_t)((attr_hnd >> 8) & 0xFFu);
    if (plen > 0u) memcpy(pkt + 12u, pay, plen);
    s5_ble_bus_test_inject_hci(pkt, 12u + (uint32_t)plen);
}

static void bb_inject_att_read(uint16_t handle, uint16_t attr_hnd) {
    uint8_t pkt[12] = {
        0x02u,
        (uint8_t)(handle & 0xFFu),
        (uint8_t)(((handle >> 8) & 0x0Fu) | 0x20u),
        0x07u, 0x00u,
        0x03u, 0x00u,
        0x04u, 0x00u,
        S5_ATT_OP_READ_REQ,
        (uint8_t)(attr_hnd & 0xFFu),
        (uint8_t)((attr_hnd >> 8) & 0xFFu),
    };
    s5_ble_bus_test_inject_hci(pkt, (uint32_t)sizeof(pkt));
}

static void bb_inject_bt_status(S5NetShmHdr *hdr, const S5BtStatus *st) {
    uint8_t *rx = s_mock_net_shm + S5_NET_RX_RING_OFF;
    uint32_t cap = hdr->rx_cap;
    S5NetFrameHdr fh;
    fh.type   = S5_NET_MSG_BT_STATUS;
    fh.len    = (uint16_t)sizeof(*st);
    fh.handle = 0;
    uint32_t pos = hdr->rx_head;
    for (uint32_t i = 0u; i < sizeof(fh); ++i) {
        rx[pos] = ((const uint8_t *)&fh)[i];
        pos = (pos + 1u) % cap;
    }
    for (uint32_t i = 0u; i < sizeof(*st); ++i) {
        rx[pos] = ((const uint8_t *)st)[i];
        pos = (pos + 1u) % cap;
    }
    uint32_t pad = ((uint32_t)sizeof(*st) + 3u) & ~3u;
    for (uint32_t i = (uint32_t)sizeof(*st); i < pad; ++i) {
        rx[pos] = 0u;
        pos = (pos + 1u) % cap;
    }
    hdr->rx_head = pos;
    (void)s5_net_poll();
}

static void test_bt_lease_and_ble_bus(void) {
    s5_cpu3_host_reset();
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_host_set_shm(s_mock_net_shm);
    s5_heap_init();
    s5_sched_init();
    s5_service_init();
    s5_net_init();
    s5_ble_bus_init();
    /* Regression: cold BT lease acquired BEFORE s5_net_set_enabled(1) must survive 0->1 bring-up */
    s5_bt_test_set_caller_owner(5);
    assert(s5_bt_lease_acquire("cold_ble") == S5_NET_OK);
    int nrc = s5_net_set_enabled(1);
    assert(nrc == S5_NET_OK);
    uint8_t lactive = 0u; char ltag[16];
    assert(s5_bt_lease_get_owner(&lactive, ltag, sizeof(ltag)) == S5_NET_OK &&
           lactive == 1u && strcmp(ltag, "cold_ble") == 0);
    s5_bt_test_set_caller_owner(1);
    assert(s5_bt_lease_acquire("other") == S5_NET_ERR_BUSY);
    s5_bt_test_set_caller_owner(5);
    assert(s5_bt_lease_release() == S5_NET_OK);
    S5NetShmHdr *hdr = (S5NetShmHdr *)s_mock_net_shm;
    hdr->linux_ready = 1u;

    /* Regression: unleased active BT owner blocks lease acquire & isolates owner refs */
    s5_bt_test_set_caller_owner(3);
    assert(s5_bt_set_enabled(1, S5_BT_FLAG_NONE) == S5_NET_OK);
    s5_bt_test_set_caller_owner(4);
    assert(s5_bt_lease_acquire("blocked") == S5_NET_ERR_BUSY);
    assert(s5_bt_set_enabled(0, 0u) == S5_NET_OK); /* no-op for non-owner with 0 refs */
    s5_bt_test_set_caller_owner(3);
    assert(s5_bt_set_enabled(0, 0u) == S5_NET_OK);
    /* CORE-P0-1: unleased s5_bt_set_enabled(1) released cleanly on owner unload */
    assert(s5_bt_set_enabled(1, S5_BT_FLAG_NONE) == S5_NET_OK);
    s5_net_release_owner(3);
    s5_bt_test_set_caller_owner(4);
    assert(s5_bt_lease_acquire("ok_now") == S5_NET_OK);
    assert(s5_bt_lease_release() == S5_NET_OK);

    /* 1. S5_SVC_BT exclusive lease arbitration */
    s5_bt_test_set_caller_owner(5);
    assert(s5_bt_lease_acquire("lumixlab") == S5_NET_OK);
    assert(s5_bt_set_enabled(1, S5_BT_FLAG_NONE) == S5_NET_OK);
    assert(s5_bt_lease_get_owner(&lactive, ltag, sizeof(ltag)) == S5_NET_OK);
    assert(lactive == 1u && strcmp(ltag, "lumixlab") == 0);

    s5_bt_test_set_caller_owner(1);
    assert(s5_bt_lease_acquire("other") == S5_NET_ERR_BUSY);
    assert(s5_bt_lease_release() == S5_NET_ERR_BUSY);
    assert(s5_bt_set_enabled(1, S5_BT_FLAG_NONE) == S5_NET_ERR_BUSY);
    assert(s5_bt_set_enabled(0, 0u) == S5_NET_ERR_BUSY); /* non-owner cannot kill lumixlab BT! */
    const uint8_t dummy_adv[3] = { 0x02u, 0x01u, 0x06u };
    const uint8_t dummy_hci[4] = { 0x01u, 0x03u, 0x0Cu, 0x00u };
    assert(s5_bt_adv_start("BAD", 0, 0u, 200u) == S5_NET_ERR_BUSY);
    assert(s5_bt_adv_raw(1u, 100u, dummy_adv, 3u, 0, 0u) == S5_NET_ERR_BUSY);
    assert(s5_bt_adv_stop() == S5_NET_ERR_BUSY);
    assert(s5_bt_hci_send(dummy_hci, 4u) == S5_NET_ERR_BUSY);
    assert(s5_bt_scan_start(1u, 60u, 30u, 0u) == S5_NET_ERR_BUSY);
    assert(s5_bt_scan_stop() == S5_NET_ERR_BUSY);

    /* BLE Bus must fail cleanly with BUSY while lumixlab holds the BT lease */
    S5BleEpOps gal_ops = { 0, bb_link_cb };
    s5_ble_bus_test_set_caller_owner(2);
    assert(s5_ble_bus_register_ep(S5_BLE_EP_GALLERY, &gal_ops, 0) == S5_NET_OK);
    assert(s5_ble_bus_set_active(S5_BLE_EP_GALLERY, 1) == S5_NET_ERR_BUSY);
    S5BleLinkInfo li;
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.lease_busy == 1u &&
           strcmp(li.lease_tag, "lumixlab") == 0);

    /* Simulate lumixlab unloading without manual cleanup -> s5_net_release_owner frees lease & ref! */
    s5_net_release_owner(5);
    assert(s5_bt_lease_get_owner(&lactive, ltag, sizeof(ltag)) == S5_NET_OK && lactive == 0u);
    s5_bt_test_set_caller_owner(-1);

    /* 2. Concurrent multi-plugin activation on S5_SVC_BLEBUS */
    s_bb_gps_cnt = s_bb_time_cnt = s_bb_link_cnt = 0u;
    S5BleEpOps gps_ops  = { bb_gps_rx, bb_link_cb };
    S5BleEpOps time_ops = { bb_time_rx, 0 };
    S5BleEpOps st_ops   = { 0, 0 };

    s5_ble_bus_test_set_caller_owner(1);
    assert(s5_ble_bus_register_ep(0x00u, &gps_ops, 0) == S5_NET_ERR_INVAL);
    assert(s5_ble_bus_register_ep(S5_BLE_EP_WIFI, &gps_ops, 0) == S5_NET_ERR_INVAL);
    assert(s5_ble_bus_register_ep(S5_BLE_EP_GPS, &gps_ops, 0) == S5_NET_OK);
    assert(s5_ble_bus_register_ep(S5_BLE_EP_TIME, &time_ops, 0) == S5_NET_OK);
    assert(s5_ble_bus_register_ep(S5_BLE_EP_CAM_STATUS, &st_ops, 0) == S5_NET_OK);
    assert(s5_ble_bus_set_active(S5_BLE_EP_GPS, 1) == S5_NET_OK);
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.bus_active == 1u && li.active_ep_count == 1u);

    s5_ble_bus_test_set_caller_owner(2);
    assert(s5_ble_bus_register_ep(S5_BLE_EP_GPS, &gal_ops, 0) == S5_NET_ERR_BUSY);
    assert(s5_ble_bus_send(S5_BLE_EP_GPS, 0u, 0u, (const uint8_t *)"X", 1u) == S5_NET_ERR_BUSY);
    assert(s5_ble_bus_set_active(S5_BLE_EP_GALLERY, 1) == S5_NET_OK);
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.active_ep_count == 2u);

    /* Simulate LE Connection Complete (handle 0x0040) */
    s5_auth_test_reset();
    const uint8_t conn_evt[] = {
        0x04u, 0x3Eu, 19u, 0x01u, 0x00u, 0x40u, 0x00u, 0x01u, 0x00u,
        0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x28u, 0x00u, 0x00u, 0x00u, 0x90u, 0x01u, 0x00u
    };
    s5_ble_bus_test_inject_hci(conn_evt, (uint32_t)sizeof(conn_evt));
    bb_inject_mtu_req(0x0040u, 185u);

    /* Stage 1 Auth Gate: pre-auth MUST suppress EV_CONNECTED, report connected=0, return ST_LOCKED, and drop GPS/TIME! */
    uint8_t att[200]; uint32_t att_len = 0u, wifi_cnt = 0u, bt_cnt = 0u;
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(s_bb_link_cnt == 0u);
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.connected == 0u);
    uint8_t gps16[16]; memset(gps16, 0x11, 16u);
    uint8_t time10[10]; memset(time10, 0x22, 10u);
    bb_inject_att_write(0x0040u, 0x0012u, gps16, 16u);
    bb_inject_att_write(0x0040u, 0x0014u, time10, 10u);
    assert(s_bb_gps_cnt == 0u && s_bb_time_cnt == 0u);
    /* Pre-auth read of WIFI_CTRL (0x0019) MUST return ST_LOCKED (5) */
    att_len = 0u;
    bb_inject_att_read(0x0040u, 0x0019u);
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len >= 17u && att[0] == S5_ATT_OP_READ_RSP && att[1] == 1u && att[2] == 5u);

    /* Read challenge from BUS_CH_AUTH (handle 0x001C): [ver=1, status=0, retry=0, nonce16] */
    att_len = 0u;
    bb_inject_att_read(0x0040u, 0x001Cu);
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len >= 21u && att[0] == S5_ATT_OP_READ_RSP && att[1] == 1u && att[2] == 0u);
    uint8_t snonce[16];
    memcpy(snonce, att + 5u, 16u);

    /* Bad BLE proof -> BUS_AUTH_ST_DENIED (2) + rotated challenge nonce */
    uint8_t cnonce[16];
    for (uint32_t i = 0u; i < 16u; ++i) cnonce[i] = (uint8_t)(0x50u + i);
    uint8_t auth_pkt[50];
    auth_pkt[0] = 1u; auth_pkt[1] = 1u;
    memcpy(auth_pkt + 2u, cnonce, 16u);
    memset(auth_pkt + 18u, 0xEE, 32u);
    bb_inject_att_write(0x0040u, 0x001Cu, auth_pkt, 50u);
    att_len = 0u;
    s5_ble_bus_test_tick(500u);
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len >= 23u && att[3] == 1u && att[4] == 2u /* DENIED */);
    assert(memcmp(att + 7u, snonce, 16u) != 0); /* Nonce rotated! */
    memcpy(snonce, att + 7u, 16u);
    assert(s_bb_link_cnt == 0u);

    /* Compute valid BLE HMAC proof against rotated nonce and write 50 B to 0x001C */
    char key[7];
    s5_auth_get_key(key);
    uint8_t kauth[32];
    s5_auth_test_derive_kauth(key, kauth);
    uint8_t msg40[40];
    memcpy(msg40, "LATHV1\0", 7u);
    msg40[7] = S5_AUTH_XPORT_BLE;
    memcpy(msg40 + 8u, snonce, 16u);
    memcpy(msg40 + 24u, cnonce, 16u);
    uint8_t proof[32];
    assert(s5_auth_hmac_sha256(kauth, msg40, 40u, proof) == S5_AUTH_OK);
    memcpy(auth_pkt + 18u, proof, 32u);
    bb_inject_att_write(0x0040u, 0x001Cu, auth_pkt, 50u);
    s5_ble_bus_test_tick(500u);
    assert(s_bb_link_cnt >= 2u && s_bb_last_link_ev == S5_BLE_EV_CONNECTED);
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.connected == 1u);

    /* ATT handles: Vendor Svc 0x0010, GPS val 0x0012, TIME val 0x0014, STAT val 0x0016, WIFI val 0x0019, AUTH val 0x001C */
    bb_inject_att_write(0x0040u, 0x0012u, gps16, 16u);
    bb_inject_att_write(0x0040u, 0x0014u, time10, 10u);
    assert(s_bb_gps_cnt == 1u && s_bb_time_cnt == 1u);

    att_len = 0u;
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);

    /* 3. Built-in EP_WIFI delegation to S5_SVC_GALIOS (with stale wlan0 IP suppression) */
    static const S5GaliosSvc mock_gal = {
        .version = S5_GALIOS_SVC_VER, .struct_size = (uint32_t)sizeof(S5GaliosSvc),
        .remote_start = bb_mock_gal_start, .remote_stop = bb_mock_gal_stop, .get_wifi_info = bb_mock_gal_info,
    };
    s_bb_gal_started = 0u; s_bb_gal_ap_up = 0u; s_bb_gal_ch = 0u; s_bb_gal_ip = 0u;
    assert(s5_service_register(S5_SVC_GALIOS, S5_GALIOS_SVC_VER, &mock_gal) == S5_OK);

    /* Native 7C4E0005 START_AP_5G */
    hdr->wifi_up = 1u; hdr->ipv4_be = 0x2D01A8C0u; /* stale wlan0 */
    const uint8_t nat_5g[4] = { 1u, 0x01u, 0x01u, 3u };
    bb_inject_att_write(0x0040u, 0x0019u, nat_5g, 4u);
    s5_ble_bus_test_tick(1000u);
    assert(s_bb_gal_started == 1u && s_bb_gal_ch == 36u);
    att_len = 0u;
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len >= 19u && att[3] == 1u && att[4] == 1u /* STARTING */);

    /* Bring up ap0 after settle window -> transitions to AP_READY with creds */
    s_bb_gal_ap_up = 1u; s_bb_gal_ip = 0x0136A8C0u;
    hdr->ipv4_be = 0x0136A8C0u;
    memcpy(hdr->if_name, "ap0", 4u);
    s5_ble_bus_test_tick(5000u);
    att_len = 0u;
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len >= 21u && att[3] == 1u && att[4] == 2u /* AP_READY */ && att[6] == 5u);

    /* Unregister S5_SVC_GALIOS -> EP_WIFI returns ERROR (FAILED) since fallback AP is removed */
    assert(s5_service_unregister(S5_SVC_GALIOS) == S5_OK);
    const uint8_t nat_start[4] = { 1u, 0x02u, 0x00u, 4u }; /* native 7C4E0005 START_AP_2G */
    bb_inject_att_write(0x0040u, 0x0019u, nat_start, 4u);
    wifi_cnt = 0u; att_len = 0u;
    s5_ble_bus_test_tick(5500u);
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(wifi_cnt == 0u);
    assert(att_len >= 19u && att[3] == 1u && att[4] == 4u /* ERROR */ && att[8] == 3u /* FAILED */);

    /* 3B. Unsolicited WIFI_CTRL change notify (STA_READY -> OFF) and silent when unchanged */
    hdr->wifi_up = 1u; hdr->ipv4_be = 0x2D01A8C0u;
    memcpy(hdr->if_name, "wlan0", 6u);
    att_len = 0u;
    s5_ble_bus_test_tick(6000u);
    s5_ble_bus_test_tick(6500u);
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len >= 19u && att[3] == 1u && att[4] == 3u /* STA_READY */);

    /* Same Wi-Fi state must NOT spam unsolicited notifications */
    att_len = 0u;
    s5_ble_bus_test_tick(7000u);
    s5_ble_bus_test_tick(7500u);
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len == 0u);

    /* Wi-Fi drops externally -> pushes unsolicited OFF notification */
    hdr->wifi_up = 0u; hdr->ipv4_be = 0u; hdr->if_name[0] = '\0';
    att_len = 0u;
    s5_ble_bus_test_tick(8000u);
    s5_ble_bus_test_tick(8500u);
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len >= 19u && att[3] == 1u && att[4] == 0u /* OFF */);

    /* 3B-2. Reconnect with prior odd wifi_poll_div must NOT emit unsolicited notify on first refresh tick */
    const uint8_t hci_disc_1[7] = { 0x04u, 0x05u, 0x04u, 0x00u, 0x40u, 0x00u, 0x13u };
    s5_ble_bus_test_inject_hci(hci_disc_1, 7u);
    const uint8_t hci_conn_2[22] = {
        0x04u, 0x3Eu, 0x13u, 0x01u, 0x00u, 0x40u, 0x00u, 0x01u, 0x01u,
        0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x18u, 0x00u, 0x00u, 0x00u, 0x90u, 0x01u, 0x00u
    };
    s5_ble_bus_test_inject_hci(hci_conn_2, 22u);
    att_len = 0u;
    s5_ble_bus_test_tick(9000u);
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(att_len == 0u);

    /* 3C. /dev/stpbt loss while connected resets GATT link & fires DISCONNECTED; flat 5s BT retry */
    S5BtStatus st_drop;
    memset(&st_drop, 0, sizeof(st_drop));
    st_drop.ready    = 0u;
    st_drop.last_err = S5_BT_ERR_OPEN_STPBT;
    bb_inject_bt_status(hdr, &st_drop);
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.connected == 0u && li.bus_active == 1u);
    assert(s_bb_last_link_ev == S5_BLE_EV_DISCONNECTED);

    st_drop.last_err = S5_BT_ERR_BUSY;
    bb_inject_bt_status(hdr, &st_drop);
    s5_ble_bus_test_tick(9500u); /* triggers retry and records bt_retry_ms = 9500 */
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    bt_cnt = 0u;
    s5_ble_bus_test_tick(12500u); /* +3s < 5s since last retry: must NOT retry */
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(bt_cnt == 0u);
    s5_ble_bus_test_tick(15000u); /* +5.5s >= 5s: MUST retry */
    bb_drain_tx_ring(hdr, att, &att_len, &wifi_cnt, &bt_cnt);
    assert(bt_cnt >= 1u);
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.bus_active == 1u);

    /* 4. Unloading owner 1 keeps bus alive (owner 2 still active); unloading owner 2 stops bus */
    s5_ble_bus_release_owner(1);
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.bus_active == 1u && li.active_ep_count == 1u);
    s5_ble_bus_release_owner(2);
    assert(s5_ble_bus_get_link_info(&li) == S5_NET_OK && li.bus_active == 0u && li.active_ep_count == 0u);
    assert(s5_bt_lease_get_owner(&lactive, ltag, sizeof(ltag)) == S5_NET_OK && lactive == 0u);

    s5_ble_bus_shutdown();
    assert(s5_net_set_enabled(0) == S5_NET_OK);
    s5_net_shutdown();
    s5_ble_bus_test_set_caller_owner(-1);
    s5_bt_test_set_caller_owner(-1);
    printf("[PASS] S5_SVC_BT Exclusive Lease + Core S5_SVC_BLEBUS Router & EP_WIFI\n");
}

static void test_pwr_core_api(void) {
    s5_var_eco_state_mock[0] = 1u;
    s5_var_eco_state_mock[1] = 0u; /* Native Auto-LVF-Off disabled */
    s5_var_eco_state_mock[2] = 1u;
    s5_var_eco_state_mock[3] = 0u;
    s5_var_poff_reason_mock  = 0u;
    s5_var_phys_pwr_sw_mock  = 1u;
    s5_var_disp_mon_mask_mock = 0u;
    s5_var_lv_standby_mock    = 0u;
    v_phys_key_gate_ret      = 0;
    v_eco_can_sleep_ret      = 9u;
    v_eco_busy_ret           = 0u;
    v_eco_timer_stop_cnt = v_eco_timer_stop_last = 0u;
    v_eco_timer_rst_cnt  = v_eco_5min_rst_cnt    = 0u;
    v_disp_mon_off_cnt   = v_disp_mon_off_last_e = v_disp_mon_off_last_m = 0u;
    v_lv_standby_cnt     = v_lv_standby_exit_cnt = v_lv_standby_skip = 0u;
    v_eco_ps_lvf_cnt     = v_eco_key_sleep_cnt   = 0u;

    /* Ensure LiveView shooting state & UI closed */
    s5_ui_close(0);
    s5_key_test_set_screen(0x1001u, 1u, 0u, 1u, 1u, 0u, 1u);

    /* Invalid mode, unknown flag bits, & null state rejected */
    assert(s5_pwr_sleep(99u, 0u) == S5_PWR_ERR_INVAL);
    assert(s5_pwr_sleep(3u, 0u) == S5_PWR_ERR_INVAL);
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, (1u << 2)) == S5_PWR_ERR_INVAL);
    assert(s5_pwr_get_state(0) == S5_PWR_ERR_INVAL);

    /* True sleep modes: S5_PWR_MODE_SLEEP_IMM (1) & S5_PWR_MODE_SLEEP_5S (2) */
    s5_var_eco_state_mock[0] = 1u;
    s5_var_phys_pwr_sw_mock = 0u;
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_IMM, 0u) == S5_PWR_ERR_POFF);
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_5S, 0u) == S5_PWR_ERR_POFF);
    s5_var_phys_pwr_sw_mock = 1u;
    s5_var_eco_state_mock[0] = 5u;
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_IMM, 0u) == S5_PWR_ERR_ALREADY);
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_5S, 0u) == S5_PWR_ERR_ALREADY);
    s5_var_eco_state_mock[0] = 4u; /* DELAY_5S: 5S returns ALREADY, IMM upgrades cleanly */
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_5S, 0u) == S5_PWR_ERR_ALREADY);
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_IMM, 0u) == S5_PWR_OK && v_eco_ps_lvf_cnt == 1u);
    s5_var_eco_state_mock[0] = 1u;
    v_eco_busy_ret = 1u;
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_IMM, 0u) == S5_PWR_ERR_BUSY);
    v_eco_busy_ret = 0u;
    v_eco_can_sleep_ret = 0u;
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_5S, 0u) == S5_PWR_ERR_BLOCKED);
    v_eco_can_sleep_ret = 9u;
    assert(s5_pwr_sleep(S5_PWR_MODE_SLEEP_5S, 0u) == S5_PWR_OK && v_eco_key_sleep_cnt == 1u);
    v_eco_ps_lvf_cnt = v_eco_key_sleep_cnt = 0u;
    s5_var_eco_state_mock[0] = 1u;

    S5PwrState st;
    assert(s5_pwr_get_state(&st) == S5_PWR_OK);
    assert(st.in_standby == 0u && st.can_standby == 1u);

    /* Safety gates when awake */
    s5_var_phys_pwr_sw_mock = 0u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_POFF);
    s5_var_phys_pwr_sw_mock = 1u;
    s5_var_poff_reason_mock = 0x08u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_POFF);
    s5_var_poff_reason_mock = 0u;

    s5_var_eco_state_mock[0] = 5u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_ALREADY);
    assert(s5_pwr_wake_standby() == S5_PWR_ERR_ALREADY);
    /* Eco FSM states 3 (PRE_MON_OFF) and 4 (DELAY_5S) rejected cleanly */
    s5_var_eco_state_mock[0] = 3u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_BUSY);
    assert(s5_pwr_get_state(&st) == S5_PWR_OK && st.can_standby == 0u);
    s5_var_eco_state_mock[0] = 4u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_BUSY);
    assert(s5_pwr_get_state(&st) == S5_PWR_OK && st.can_standby == 0u);
    s5_var_eco_state_mock[0] = 1u;

    v_eco_busy_ret = 1u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_BUSY);
    v_eco_busy_ret = 0u;

    v_eco_can_sleep_ret = 0u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_BLOCKED);
    v_eco_can_sleep_ret = 9u;

    /* Non-LV rejected unless S5_PWR_F_ALLOW_NON_LV is set */
    s5_key_test_set_screen(0x7001u, 1u, 0u, 0u, 1u, 0u, 1u); /* Menu */
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_NOT_LV);
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, S5_PWR_F_ALLOW_NON_LV) == S5_PWR_OK);
    assert(s5_var_eco_state_mock[1] == 0u && s5_var_disp_mon_mask_mock == 2u && s5_var_lv_standby_mock == 1u);
    assert(s5_pwr_wake_standby() == S5_PWR_OK);
    assert(s5_var_disp_mon_mask_mock == 0u && s5_var_lv_standby_mock == 0u);
    s5_key_test_set_screen(0x1001u, 1u, 0u, 1u, 1u, 0u, 1u);

    /* UI-open check & S5_PWR_F_CLOSE_UI (must NOT close UI if busy gate fails!) */
    s5_ui_init();
    S5UiHandle pg = s5_ui_create_page("pwr.t", 0x54525750u);
    assert(pg >= 0);
    s5_ui_open(pg);
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_UI_OPEN);
    v_eco_busy_ret = 1u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, S5_PWR_F_CLOSE_UI) == S5_PWR_ERR_BUSY);
    assert(s5_ui_is_open() == 1);
    v_eco_busy_ret = 0u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, S5_PWR_F_CLOSE_UI) == S5_PWR_OK);
    assert(s5_ui_is_open() == 0);
    assert(s5_pwr_wake_standby() == S5_PWR_OK);

    /* lv_standby_enter skip (previous exit still settling) reverts monitor blank & returns BUSY */
    v_eco_timer_stop_cnt = v_eco_timer_rst_cnt = v_eco_5min_rst_cnt = 0u;
    v_disp_mon_off_cnt = v_lv_standby_cnt = v_lv_standby_exit_cnt = 0u;
    s5_var_eco_state_mock[0] = 1u;
    s5_var_eco_state_mock[1] = 0u;
    v_lv_standby_skip = 1u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_ERR_BUSY);
    assert(s5_var_disp_mon_mask_mock == 0u && s5_var_lv_standby_mock == 0u);
    v_lv_standby_skip = 0u;

    /* Normal standby entry preserves state[1]==0, blanks monitor & enters LV standby */
    v_eco_timer_stop_cnt = v_eco_timer_rst_cnt = v_eco_5min_rst_cnt = 0u;
    v_disp_mon_off_cnt = v_lv_standby_cnt = v_lv_standby_exit_cnt = 0u;
    s5_var_eco_state_mock[0] = 1u;
    s5_var_eco_state_mock[1] = 0u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_OK);
    assert(s5_var_eco_state_mock[0] == 2u && s5_var_eco_state_mock[1] == 0u);
    assert(s5_var_disp_mon_mask_mock == 2u && s5_var_lv_standby_mock == 1u);
    assert(v_eco_timer_stop_cnt == 1u && v_eco_timer_stop_last == 1u);
    assert(v_disp_mon_off_cnt == 1u && v_disp_mon_off_last_e == 1u && v_disp_mon_off_last_m == 2u);
    assert(v_lv_standby_cnt == 1u);

    assert(s5_pwr_get_state(&st) == S5_PWR_OK);
    assert(st.in_standby == 1u && st.can_standby == 1u);

    /* Idempotent standby re-entry succeeds even if display-off drops LiveView & gate */
    s5_key_test_set_screen(0x1001u, 1u, 0u, 0u, 0u, 1u, 1u);
    v_eco_can_sleep_ret = 0u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_OK);
    assert(v_eco_timer_stop_cnt == 2u && v_lv_standby_cnt == 1u);
    v_eco_can_sleep_ret = 9u;

    /* keep_awake(1) in standby MUST NOT call s5_fw_eco_timer_reset() */
    s5_pwr_keep_awake(1);
    assert(v_eco_timer_rst_cnt == 0u);
    assert(v_eco_timer_stop_cnt == 3u && v_eco_5min_rst_cnt == 1u);

    /* keep_awake(1) respects physical key gate */
    v_phys_key_gate_ret = 1;
    s5_pwr_keep_awake(1);
    assert(v_eco_timer_stop_cnt == 3u && v_eco_5min_rst_cnt == 1u);
    v_phys_key_gate_ret = 0;

    /* Native wake simulation with eco_state[1]==0: eco_timer_reset clears lv_standby leaving disp_mon_mask=2;
     * s5_pwr_poll_tick() completes disp_mon_off_set(0, 2) immediately. */
    s5_fw_eco_timer_reset();
    assert(s5_var_lv_standby_mock == 0u && s5_var_disp_mon_mask_mock == 2u);
    s5_pwr_poll_tick();
    assert(s5_var_disp_mon_mask_mock == 0u && v_disp_mon_off_last_e == 0u && v_disp_mon_off_last_m == 2u);

    /* Re-enter standby for explicit wake checks */
    s5_key_test_set_screen(0x1001u, 1u, 0u, 1u, 1u, 0u, 1u);
    s5_var_eco_state_mock[0] = 1u;
    s5_var_eco_state_mock[1] = 0u;
    v_eco_timer_rst_cnt = v_lv_standby_exit_cnt = 0u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_OK);

    /* Wake standby fails with BUSY when eco_busy_check() != 0 */
    v_eco_busy_ret = 1u;
    assert(s5_pwr_wake_standby() == S5_PWR_ERR_BUSY);
    assert(v_eco_timer_rst_cnt == 0u && s5_var_eco_state_mock[0] == 2u);
    v_eco_busy_ret = 0u;

    /* Explicit wake calls disp_mon_off_set(0, 2) + lv_standby_exit() + eco_timer_reset() */
    assert(s5_pwr_wake_standby() == S5_PWR_OK);
    assert(v_eco_timer_rst_cnt == 1u && v_lv_standby_exit_cnt == 1u);
    assert(s5_var_disp_mon_mask_mock == 0u && s5_var_lv_standby_mock == 0u && s5_var_eco_state_mock[0] == 0u);
    assert(s5_pwr_wake_standby() == S5_PWR_OK);
    assert(v_eco_timer_rst_cnt == 1u);

    /* keep_awake(1) while awake calls both eco_timer_reset and eco_5min_reset */
    uint32_t rst_before = v_eco_timer_rst_cnt;
    uint32_t r5_before  = v_eco_5min_rst_cnt;
    s5_pwr_keep_awake(1);
    assert(v_eco_timer_rst_cnt == rst_before + 1u && v_eco_5min_rst_cnt == r5_before + 1u);

    /* Option A: EVF eye-sensor bit masking (pkt[0x32] bits 2..3) during soft standby */
    v_eye_sensor_calls = 0u;
    v_eye_sensor_seen_b32 = 0u;
    uint8_t pkt[88];
    memset(pkt, 0, sizeof(pkt));
    s5_pwr_init();
    s5_var_eco_state_mock[0] = 1u;
    s5_var_eco_state_mock[1] = 0u;
    s5_var_poff_reason_mock  = 0u;
    s5_var_phys_pwr_sw_mock  = 1u;
    s5_var_disp_mon_mask_mock = 0u;
    s5_var_lv_standby_mock    = 0u;
    s5_key_test_set_screen(0x1001u, 1u, 0u, 1u, 1u, 0u, 1u);

    /* 1. Awake -> passthrough (pkt[0x32] unmodified) */
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_calls == 1u && v_eye_sensor_seen_b32 == 0xA4u && pkt[0x32] == 0xA4u);

    /* 2. Soft standby -> ALWAYS forwards, masks ONLY bits 2..3 to prev_eye_byte (0xA4 -> 0xA0) */
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_OK);
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_calls == 2u && v_eye_sensor_seen_b32 == 0xA0u && pkt[0x32] == 0xA0u);

    /* Reverse edge (away while prev was near): 0xA0 with prev=0x04 -> 0xA4 */
    pkt[0x32] = 0xA0u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x04u, mock_eye_sensor_fn);
    assert(v_eye_sensor_calls == 3u && v_eye_sensor_seen_b32 == 0xA4u && pkt[0x32] == 0xA4u);

    /* 3. Power-off / dram_sleep -> unmodified passthrough even while s_standby_armed */
    s5_var_phys_pwr_sw_mock = 0u;
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_seen_b32 == 0xA4u);
    s5_var_phys_pwr_sw_mock = 1u;
    s5_var_poff_reason_mock = 0x08u;
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_seen_b32 == 0xA4u);
    s5_var_poff_reason_mock = 0u;
    s5_var_eco_state_mock[0] = 5u;
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_seen_b32 == 0xA4u);
    s5_var_eco_state_mock[0] = 2u;
    assert(v_eye_sensor_calls == 6u);

    /* 4. S1/key wake drops lv_standby to 0 (even before poll_tick clears disp_mon_mask) -> unmodified */
    s5_var_lv_standby_mock = 0u;
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_calls == 7u && v_eye_sensor_seen_b32 == 0xA4u);
    s5_pwr_poll_tick();

    /* 5. Re-enter standby, wake_standby() & shutdown_poweroff() -> unmodified after wake/shutdown */
    s5_var_eco_state_mock[0] = 1u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_OK);
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_calls == 8u && v_eye_sensor_seen_b32 == 0xA0u);
    assert(s5_pwr_wake_standby() == S5_PWR_OK);
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_calls == 9u && v_eye_sensor_seen_b32 == 0xA4u);
    s5_var_eco_state_mock[0] = 1u;
    assert(s5_pwr_sleep(S5_PWR_MODE_STANDBY, 0u) == S5_PWR_OK);
    s5_pwr_shutdown_poweroff();
    pkt[0x32] = 0xA4u;
    s5_pwr_test_eye_sensor_hook(pkt, 0x00u, mock_eye_sensor_fn);
    assert(v_eye_sensor_calls == 10u && v_eye_sensor_seen_b32 == 0xA4u);

    s5_var_eco_state_mock[0] = 1u;
    s5_var_eco_state_mock[1] = 1u;
    s5_var_disp_mon_mask_mock = 0u;
    s5_var_lv_standby_mock    = 0u;
    printf("[PASS] Core Power / Standby / Keep-Awake / EVF Eye-Sensor API (S5SysSvc v4)\n");
}

static uint32_t s_auth_tcp_acc = 0u;
static uint32_t s_auth_tcp_rx_len = 0u;
static uint8_t  s_auth_tcp_rx[64];

static void auth_tcp_accept(void *ctx, int32_t lid, int32_t cid, uint32_t ip, uint16_t port) {
    (void)ctx; (void)lid; (void)cid; (void)ip; (void)port;
    s_auth_tcp_acc++;
}

static void auth_tcp_event(void *ctx, int32_t cid, uint32_t ev, const uint8_t *data, uint32_t len) {
    (void)ctx; (void)cid;
    if (ev == S5_NET_EV_DATA && data && len <= sizeof(s_auth_tcp_rx)) {
        memcpy(s_auth_tcp_rx, data, len);
        s_auth_tcp_rx_len = len;
    }
}

static void test_s5_auth_and_gates(void) {
    /* 1. Cross-check KDF + HMAC vector with Swift CryptoKit */
    static const uint8_t exp_kauth[32] = {
        0xd6,0x54,0xca,0xc4,0x9b,0x2e,0x80,0x02,0x4a,0xc3,0x5c,0x23,0x19,0xfb,0x64,0x5e,
        0x65,0x7b,0xa3,0xfb,0xa4,0x6b,0xa5,0x93,0x09,0xc4,0x15,0xf0,0x5f,0x3b,0x03,0x43
    };
    static const uint8_t exp_proof[32] = {
        0xcc,0x12,0xec,0x3f,0xd3,0x52,0xed,0x12,0x36,0xbc,0x12,0xf7,0x30,0x00,0x69,0x46,
        0xf1,0x3b,0xf1,0x2e,0x8e,0xff,0xa0,0x06,0x67,0x02,0x26,0xa8,0x99,0x58,0x1e,0x09
    };
    uint8_t k[32], proof[32], sn[16], cn[16], msg[40];
    s5_auth_test_derive_kauth("7K9P2M", k);
    assert(memcmp(k, exp_kauth, 32u) == 0);
    for (uint32_t i = 0u; i < 16u; ++i) { sn[i] = (uint8_t)(0x10u + i); cn[i] = (uint8_t)(0x20u + i); }
    memcpy(msg, "LATHV1\0", 7u);
    msg[7] = S5_AUTH_XPORT_TCP;
    memcpy(msg + 8u, sn, 16u);
    memcpy(msg + 24u, cn, 16u);
    assert(s5_auth_hmac_sha256(k, msg, 40u, proof) == S5_AUTH_OK);
    assert(memcmp(proof, exp_proof, 32u) == 0);

    /* 2. Key normalization, epoch rotation, and global lockout (3->2s, 5->15s, 8->300s) */
    s5_auth_test_reset();
    s5_auth_test_set_now_ms(1000u);
    char k0[7], k1[7];
    s5_auth_get_key(k0);
    assert(strlen(k0) == 6u);
    uint32_t retry = 0u;
    assert(s5_auth_verify_plain_key(k0, 6u, &retry) == S5_AUTH_OK);
    char low[8];
    for (int i = 0; i < 3; ++i) low[i] = (k0[i] >= 'A' && k0[i] <= 'Z') ? (char)(k0[i] + 32) : k0[i];
    low[3] = '-';
    for (int i = 3; i < 6; ++i) low[i + 1] = k0[i];
    low[7] = '\0';
    assert(s5_auth_verify_plain_key(low, 7u, &retry) == S5_AUTH_OK);

    assert(s5_auth_verify_plain_key("XXXXXX", 6u, &retry) == S5_AUTH_ERR_DENIED);
    assert(s5_auth_verify_plain_key("XXXXXX", 6u, &retry) == S5_AUTH_ERR_DENIED);
    assert(s5_auth_verify_plain_key("XXXXXX", 6u, &retry) == S5_AUTH_ERR_LOCKED && retry == 2u);
    assert(s5_auth_verify_plain_key(k0, 6u, &retry) == S5_AUTH_ERR_LOCKED);
    s5_auth_test_set_now_ms(4000u);
    assert(s5_auth_verify_plain_key("XXXXXX", 6u, &retry) == S5_AUTH_ERR_LOCKED && retry == 2u);
    s5_auth_test_set_now_ms(7000u);
    assert(s5_auth_verify_plain_key("XXXXXX", 6u, &retry) == S5_AUTH_ERR_LOCKED && retry == 15u);
    s5_auth_test_set_now_ms(23000u);
    assert(s5_auth_verify_plain_key("XXXXXX", 6u, &retry) == S5_AUTH_ERR_LOCKED && retry == 15u);
    s5_auth_test_set_now_ms(39000u);
    assert(s5_auth_verify_plain_key("XXXXXX", 6u, &retry) == S5_AUTH_ERR_LOCKED && retry == 15u);
    s5_auth_test_set_now_ms(55000u);
    assert(s5_auth_verify_plain_key("XXXXXX", 6u, &retry) == S5_AUTH_ERR_LOCKED && retry == 300u);

    /* P2-1 regression: s5_auth_rotate_epoch() success & SD-fail rollback MUST NOT post zombie s5_sched jobs! */
    s5_sched_init();
    s5_kv_set_ready(1u);
    assert(s5_auth_rotate_epoch(k1) != S5_AUTH_ERR_INVAL);
    assert(strcmp(k0, k1) != 0);
    {
        S5SchedStats sst_auth;
        s5_sched_get_stats(&sst_auth);
        assert(sst_auth.pending_jobs == 0u && s5_kv_is_async_pending() == 0);
        char k_fail[8];
        v_fail_open_path_a = "A:\\S5_UD_T.BIN";
        v_fail_open_path_b = "B:\\S5_UD_T.BIN";
        assert(s5_auth_rotate_epoch(k_fail) == S5_AUTH_ERR_PERSIST);
        v_fail_open_path_a = 0;
        v_fail_open_path_b = 0;
        s5_sched_get_stats(&sst_auth);
        assert(sst_auth.pending_jobs == 0u && s5_kv_is_async_pending() == 0);
    }
    assert(s5_auth_verify_plain_key(k1, 6u, &retry) == S5_AUTH_OK);
    /* Unified custom secret check shares the global lockout table */
    assert(s5_auth_verify_secret("mysecret", 8u, "mysecret", &retry) == S5_AUTH_OK);
    assert(s5_auth_verify_secret("wrong!", 6u, "mysecret", &retry) == S5_AUTH_ERR_DENIED);
    assert(s5_auth_verify_secret("wrong!", 6u, "mysecret", &retry) == S5_AUTH_ERR_DENIED);
    assert(s5_auth_verify_secret("wrong!", 6u, "mysecret", &retry) == S5_AUTH_ERR_LOCKED && retry == 2u);

    /* 3. Transparent TCP LATH gate for non-exempt plugin & lumixlab.s5p exemption */
    s5_auth_test_reset();
    s5_auth_test_set_now_ms(1000u);
    memset(s_mock_net_shm, 0, sizeof(s_mock_net_shm));
    s5_net_host_set_shm(s_mock_net_shm);
    s5_net_init();
    assert(s5_net_set_enabled(1) == S5_NET_OK);
    S5NetShmHdr *hdr = (S5NetShmHdr *)s_mock_net_shm;
    hdr->linux_ready = 1u;
    hdr->entropy_seq = 1u;
    for (uint32_t i = 0u; i < 32u; ++i) hdr->entropy[i] = (uint8_t)(0x77u + i);

    memset(&g_plugin_ledger, 0, sizeof(g_plugin_ledger));
    strcpy(g_plugin_ledger.records[0].name, "galios.s5p");
    strcpy(g_plugin_ledger.records[1].name, "lumixlab.s5p");

    s5_bt_test_set_caller_owner(0);
    int lid_gal = s5_net_tcp_listen(5588u, auth_tcp_accept, auth_tcp_event, 0);
    assert(lid_gal >= 0);
    s5_bt_test_set_caller_owner(1);
    int lid_lab = s5_net_tcp_listen(80u, auth_tcp_accept, auth_tcp_event, 0);
    assert(lid_lab >= 0);
    s5_bt_test_set_caller_owner(-1);

    /* Drain listen frames */
    hdr->tx_tail = hdr->tx_head;

    /* Inject ACCEPT for galios.s5p (cid=0) */
    s_auth_tcp_acc = 0u; s_auth_tcp_rx_len = 0u;
    uint8_t *rx = s_mock_net_shm + S5_NET_RX_RING_OFF;
    uint8_t *tx = s_mock_net_shm + S5_NET_TX_RING_OFF;
    uint32_t pos = hdr->rx_head;
    S5NetFrameHdr fh = { S5_NET_MSG_ACCEPT_EV, (uint16_t)sizeof(S5NetAcceptEv), 0 };
    S5NetAcceptEv aev = { (int32_t)lid_gal, 0x0236A8C0u, 12345u, 0u };
    memcpy(rx + pos, &fh, sizeof(fh)); pos += (uint32_t)sizeof(fh);
    memcpy(rx + pos, &aev, sizeof(aev)); pos += (uint32_t)((sizeof(aev) + 3u) & ~3u);
    hdr->rx_head = pos;
    assert(s5_net_poll() == 1);
    assert(s_auth_tcp_acc == 0u); /* Blocked until LATH succeeds! */
    /* External send/close MUST be blocked while conn is in auth_state == 1 */
    assert(s5_net_tcp_send(0, "HI", 2u) == S5_NET_ERR_NOT_FOUND);
    assert(s5_net_tcp_close(0) == S5_NET_ERR_NOT_FOUND);

    /* Extract 24B LATH challenge from TX ring */
    S5NetFrameHdr tfh;
    memcpy(&tfh, tx + hdr->tx_tail, sizeof(tfh));
    assert(tfh.type == S5_NET_MSG_SEND_DATA && tfh.len == 24u);
    uint8_t chal[24];
    memcpy(chal, tx + hdr->tx_tail + sizeof(tfh), 24u);
    assert(memcmp(chal, "LATH", 4u) == 0 && chal[4] == 1u && chal[5] == 0x01u);
    hdr->tx_tail = (hdr->tx_tail + sizeof(tfh) + 24u) % hdr->tx_cap;

    /* Build valid 56B LATH proof + 4B trailing plugin payload */
    char gkey[7];
    s5_auth_get_key(gkey);
    s5_auth_test_derive_kauth(gkey, k);
    memcpy(msg, "LATHV1\0", 7u);
    msg[7] = S5_AUTH_XPORT_TCP;
    memcpy(msg + 8u, chal + 8u, 16u);
    memcpy(msg + 24u, cn, 16u);
    assert(s5_auth_hmac_sha256(k, msg, 40u, proof) == S5_AUTH_OK);
    uint8_t rx_pkt[60];
    memcpy(rx_pkt, "LATH", 4u); rx_pkt[4] = 1u; rx_pkt[5] = 0x02u; rx_pkt[6] = 0u; rx_pkt[7] = 0u;
    memcpy(rx_pkt + 8u, cn, 16u);
    memcpy(rx_pkt + 24u, proof, 32u);
    memcpy(rx_pkt + 56u, "PING", 4u);
    fh.type = S5_NET_MSG_RECV_DATA; fh.len = 60u; fh.handle = 0;
    memcpy(rx + pos, &fh, sizeof(fh)); pos += (uint32_t)sizeof(fh);
    memcpy(rx + pos, rx_pkt, 60u); pos += 60u;
    hdr->rx_head = pos;
    assert(s5_net_poll() == 1);
    assert(s_auth_tcp_acc == 1u);
    assert(s_auth_tcp_rx_len == 4u && memcmp(s_auth_tcp_rx, "PING", 4u) == 0);
    /* Verify 8B LATH OK ack */
    memcpy(&tfh, tx + hdr->tx_tail, sizeof(tfh));
    assert(tfh.type == S5_NET_MSG_SEND_DATA && tfh.len == 8u);
    assert(memcmp(tx + hdr->tx_tail + sizeof(tfh), "LATH\x01\x00\x00\x00", 8u) == 0);
    hdr->tx_tail = (hdr->tx_tail + sizeof(tfh) + 8u) % hdr->tx_cap;

    /* Inject ACCEPT for lumixlab.s5p (cid=1) -> EXEMPT, on_accept fires immediately! */
    aev.listener_id = (int32_t)lid_lab;
    fh.type = S5_NET_MSG_ACCEPT_EV; fh.len = (uint16_t)sizeof(aev); fh.handle = 1;
    memcpy(rx + pos, &fh, sizeof(fh)); pos += (uint32_t)sizeof(fh);
    memcpy(rx + pos, &aev, sizeof(aev)); pos += (uint32_t)((sizeof(aev) + 3u) & ~3u);
    hdr->rx_head = pos;
    assert(s5_net_poll() == 1);
    assert(s_auth_tcp_acc == 2u);
    assert(hdr->tx_tail == hdr->tx_head); /* Zero LATH challenge sent! */

    /* S5_OWNER_HOTRUN MUST fail closed and require LATH */
    s5_bt_test_set_caller_owner((int32_t)S5_PLUGIN_MAX_COUNT);
    int lid_hr = s5_net_tcp_listen(6000u, auth_tcp_accept, auth_tcp_event, 0);
    assert(lid_hr >= 0);
    s5_bt_test_set_caller_owner(-1);
    hdr->tx_tail = hdr->tx_head;
    aev.listener_id = (int32_t)lid_hr;
    fh.type = S5_NET_MSG_ACCEPT_EV; fh.len = (uint16_t)sizeof(aev); fh.handle = 2;
    memcpy(rx + pos, &fh, sizeof(fh)); pos += (uint32_t)sizeof(fh);
    memcpy(rx + pos, &aev, sizeof(aev)); pos += (uint32_t)((sizeof(aev) + 3u) & ~3u);
    hdr->rx_head = pos;
    assert(s5_net_poll() == 1);
    assert(s_auth_tcp_acc == 2u);
    memcpy(&tfh, tx + hdr->tx_tail, sizeof(tfh));
    assert(tfh.type == S5_NET_MSG_SEND_DATA && tfh.len == 24u);
    hdr->tx_tail = hdr->tx_head;

    /* s5_net_tcp_unlisten() while cid=2 is in auth_state == 1 closes cid=2 cleanly */
    assert(s5_net_tcp_unlisten(lid_hr) == S5_NET_OK);
    memcpy(&tfh, tx + hdr->tx_tail, sizeof(tfh));
    assert(tfh.type == S5_NET_MSG_CLOSE_CONN && tfh.handle == 2);
    hdr->tx_tail = hdr->tx_head;

    /* Rotating epoch revokes authenticated TCP conn (cid=0) on next poll! */
    char k2[7];
    (void)s5_auth_rotate_epoch(k2);
    (void)s5_net_poll();
    memcpy(&tfh, tx + hdr->tx_tail, sizeof(tfh));
    assert(tfh.type == S5_NET_MSG_CLOSE_CONN && tfh.handle == 0);
    s5_net_shutdown();
}

int main(void) {
    test_pwr_core_api();
    test_hook_engine();
    test_ui_framework();
    test_i18n();
    test_kv_service();
    test_net_and_stream_fs();
    test_c3_exec_bridge();
    test_review_hardening_guards();
    test_budp_api_and_perf_mode();
    test_cpu3_bundle_and_hotload();
    test_wifi_ui_osk_and_bench();
    test_fs_v2_ops();
    test_gl_lookup();
    test_burst_logic();
    test_devlink_and_ownership();
    test_heap_service();
    test_highres_jpeg_layouts();
    test_photo_pipeline_sdk();
    test_dir_list();
    test_key_service();
    test_ble_gatt_generic();
    test_geotag_core_and_l2cap();
    test_bt_lease_and_ble_bus();
    test_s5_auth_and_gates();
    test_ble_gatt_lumix_lab();
    test_lab_tls_resumption();
    test_lab_gallery_video_and_thumb();
    test_sched_and_sync();
    printf("[PASS] Tier 1 Host Tests: Hook Engine (19/19, ABC*->AC*->C*, -7, -2) + UI Framework + Single-File Staged Async KV + s5_net/s5_bt/ZC + DevLink PTP + Managed DRAM Heap + Photo Pipeline SDK + s5_dir_list + s5_key + s5_sched/s5_sync + BLE GATT (Generic + LUMIX Lab) + LUMIX Lab TLS Resumption & Gallery/Video\n");
    return 0;
}
