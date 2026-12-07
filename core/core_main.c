/* Stage-2 Core Runtime (A:\S5_DEVKIT.BIN @ 0x07100000)
 *
 * Hosts:
 *   1. Clean-slate Tail-Appended Chained Dynamic Hook Engine (s5_hook.c)
 *   2. Dynamic UI Framework (s5_ui_mgr.c + s5_ui_render.c) matching LUMIX_UI_DESIGN_SPEC.md
 *      - Entry: Setup -> Others -> "自定义控制面板" (Online Manual 0x01CA @ 0x0685942A)
 *      - 3-Tier Dynamic Refresh + 4-Way Pure-C Anti-Penetration + TLV Config Persistence
 *   3. Strictly Explicit LIST.TXT Multi-Plugin Relocatable Loader (s5_plugin_mgr.c)
 *   4. Core safety self-tests (16-region firewall & Thumb-2 PC-relative rejector)
 */
#include "s5_sdk.h"
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"
#include "s5_devlink.h"

#define CORE_MAGIC              0x33524F43u /* "COR3" */
#define VA_UNSAFE_PCREL_SITE    0x06832924u /* Real stock cbz r0 -> MUST reject (-5) */
#define VA_CH4_PROTECTED        0x063C8BE2u /* Ch4 early boot -> MUST block (-2) */
#define VA_SAFE_UPDATER_GATE    0x070F8000u /* Safe-To-Flash gate -> MUST block (-2) */
#define VA_POWER_OFF_DRAM_SLEEP 0x0644F9BEu /* Sole dram_sleep / power-off entry in 03_program.bin */

typedef struct {
    uint32_t magic;
    uint32_t init_count;
    int32_t  rc_unsafe_pcrel;   /* MUST be S5_HOOK_ERR_UNSAFE_PROLOGUE (-5) */
    int32_t  rc_ch4_firewall;   /* MUST be S5_HOOK_ERR_PROTECTED (-2) */
    int32_t  rc_gate_firewall;  /* MUST be S5_HOOK_ERR_PROTECTED (-2) */
    int32_t  plugins_loaded;
    uint32_t ui_item_count;
    uint32_t ui_page_count;
    uint32_t ui_hud_count;
} S5CoreState;

S5CoreState g_core_state;

static void core_cold_reboot(void);

static const S5CoreApi g_core_api = {
    .abi_major            = S5_PLUGIN_ABI_MAJOR,
    .struct_size          = (uint32_t)sizeof(S5CoreApi),
    .hook_bl              = s5_hook_bl,
    .hook_inline          = s5_hook_inline,
    .hook_remove          = s5_hook_remove,
    .hook_active_count    = s5_hook_active_count,
    .dcache_clean         = s5_dcache_clean,
    .dcache_clean_inv     = s5_dcache_clean_inv,
    .icache_sync_smp      = s5_icache_sync_smp,
    .yield_ms             = s5_yield_ms,
    .file_read_all        = s5_file_read_all,
    .file_write_all       = s5_file_write_all,
    .gfx_rect_rgba8       = s5_gfx_rect_rgba8,
    .gfx_fill_rrect       = s5_ui_gfx_fill_rrect,
    .gfx_draw_text        = s5_ui_gfx_draw_text,
    .gfx_measure_text     = s5_ui_gfx_measure_text,
    .fw_egl_query_surface = s5_fw_egl_query_surface,
    .fw_commit_ui         = s5_fw_commit_ui,
    .ui_add_l1_tab        = s5_ui_add_l1_tab,
    .ui_add_l2_tab        = s5_ui_add_l2_tab,
    .ui_create_page       = s5_ui_create_page,
    .ui_register_item     = s5_ui_register_item,
    .ui_unregister_item   = s5_ui_unregister_item,
    .ui_register_hud      = s5_ui_register_hud,
    .ui_set_hud_visible   = s5_ui_set_hud_visible,
    .ui_invalidate        = s5_ui_invalidate,
    .ui_mark_cfg_dirty    = s5_ui_mark_cfg_dirty,
    .ui_toast             = s5_ui_toast,
    .ui_show_dialog       = s5_ui_show_dialog,
    .ui_close_dialog      = s5_ui_close_dialog,
    .ui_is_open           = s5_ui_is_open,
    .ui_open              = s5_ui_open,
    .ui_close             = s5_ui_close,
    .log_str              = s5_log_str,
    .trace_push           = s5_plugin_trace_push,
    .kv_open_self         = s5_kv_open_self,
    .kv_mod_name          = s5_kv_mod_name,
    .kv_get_i32           = s5_kv_get_i32,
    .kv_set_i32           = s5_kv_set_i32,
    .kv_get_u32           = s5_kv_get_u32,
    .kv_set_u32           = s5_kv_set_u32,
    .kv_get_i64           = s5_kv_get_i64,
    .kv_set_i64           = s5_kv_set_i64,
    .kv_get_str           = s5_kv_get_str,
    .kv_set_str           = s5_kv_set_str,
    .kv_get_blob          = s5_kv_get_blob,
    .kv_set_blob          = s5_kv_set_blob,
    .kv_exists            = s5_kv_exists,
    .kv_del               = s5_kv_del,
    .kv_clear_self        = s5_kv_clear_self,
    .kv_flush             = s5_kv_flush,
    .register_deinit      = s5_plugin_register_deinit,
    .heap_alloc               = s5_heap_alloc,
    .heap_free                = s5_heap_free,
    .heap_get_stats           = s5_heap_get_stats,
    .photo_register           = s5_photo_register,
    .photo_unregister         = s5_photo_unregister,
    .photo_set_active         = s5_photo_set_active,
    .photo_notify_cfg_changed = s5_photo_notify_cfg_changed,
    .photo_get_dag_stats      = s5_photo_get_dag_stats,
    .photo_set_exif           = s5_photo_set_exif,
    .file_open                = s5_file_open,
    .file_read                = s5_file_stream_read,
    .file_write               = s5_file_stream_write,
    .file_seek                = s5_file_stream_seek,
    .file_close               = s5_file_stream_close,
    .dir_list                 = s5_dir_list,
    .key_register             = s5_key_register,
    .key_unregister           = s5_key_unregister,
    .key_set_active           = s5_key_set_active,
    .key_get_screen_state     = s5_key_get_screen_state,
    .key_get_desc             = s5_key_get_desc,
    .key_desc_count           = s5_key_desc_count,
    .is_live_shooting_view    = s5_is_live_shooting_view,
    .key_register_action      = s5_key_register_action,
    .key_unregister_action    = s5_key_unregister_action,
    .key_action_set_binding   = s5_key_action_set_binding,
    .key_action_get_binding   = s5_key_action_get_binding,
    .key_learn_start          = s5_key_learn_start,
    .key_learn_cancel         = s5_key_learn_cancel,
    .key_get_last_capture     = s5_key_get_last_capture,
    .file_validate_83         = s5_file_validate_83,
    .fw_sha256                = s5_fw_sha256,
    .hw_cold_reboot           = core_cold_reboot,
    .net_set_enabled          = s5_net_set_enabled,
    .net_is_enabled           = s5_net_is_enabled,
    .net_get_status           = s5_net_get_status,
    .net_tcp_listen           = s5_net_tcp_listen,
    .net_tcp_unlisten         = s5_net_tcp_unlisten,
    .net_tcp_connect          = s5_net_tcp_connect,
    .net_tcp_send             = s5_net_tcp_send,
    .net_tcp_close            = s5_net_tcp_close,
    .net_poll                 = s5_net_poll,
    .net_udp_open             = s5_net_udp_open,
    .net_udp_sendto           = s5_net_udp_sendto,
    .net_udp_close            = s5_net_udp_close,
    .bt_set_enabled           = s5_bt_set_enabled,
    .bt_get_status            = s5_bt_get_status,
    .bt_register_cb           = s5_bt_register_cb,
    .bt_unregister_cb         = s5_bt_unregister_cb,
    .bt_hci_send              = s5_bt_hci_send,
    .bt_scan_start            = s5_bt_scan_start,
    .bt_scan_stop             = s5_bt_scan_stop,
    .bt_adv_start             = s5_bt_adv_start,
    .bt_adv_stop              = s5_bt_adv_stop,
    .net_zc_tx_alloc          = s5_net_zc_tx_alloc,
    .net_zc_tx_free           = s5_net_zc_tx_free,
    .net_zc_tx_send_tcp       = s5_net_zc_tx_send_tcp,
    .net_zc_tx_send_udp       = s5_net_zc_tx_send_udp,
    .net_zc_rx_retain         = s5_net_zc_rx_retain,
    .net_zc_rx_release        = s5_net_zc_rx_release,
    .net_udp_get_port         = s5_net_udp_get_port,
    .net_wifi_ctrl            = s5_net_wifi_ctrl,
    .net_send_phys            = s5_net_send_phys,
    .bt_adv_raw               = s5_bt_adv_raw,
    .ui_set_hud_touch         = s5_ui_set_hud_touch,
};

static volatile S5BootstrapEnv *s_boot_env       = 0;
static S5HookId                 s_hk_power_off   = S5_HOOK_INVALID_ID;
static void                   (*s_next_power_off)(void) = 0;
static volatile uint32_t        s_powering_off   = 0u;

static void dummy_stub(void) {}

#ifndef S5_HOST_TEST
#define VA_UI_TOUCH_MESSAGE_CALL 0x06475BCCu

enum {
    REAR_TOUCH_DOWN = 1u,
    REAR_TOUCH_UP = 2u,
    REAR_TOUCH_MOVE = 3u,
    REAR_TOUCH_WIDTH = 640u,
    REAR_TOUCH_HEIGHT = 480u,
    REAR_LCD_WIDTH = 960u,
    REAR_LCD_HEIGHT = 640u,
    TOUCH_QUEUE_SIZE = 16u,
};

typedef enum {
    TOUCH_OWNER_NONE,
    TOUCH_OWNER_STOCK,
    TOUCH_OWNER_MENU,
    TOUCH_OWNER_HUD,
} CoreTouchOwner;

typedef struct {
    uint32_t epoch;
    S5UiHandle hud; /* S5_UI_INVALID_HANDLE routes to the shared menu. */
    uint16_t x;
    uint16_t y;
    uint8_t action;
} CoreTouchEvent;

static void (*s_next_touch_message)(uint16_t *packet);
static S5HookId s_touch_hook_id = S5_HOOK_INVALID_ID;
static CoreTouchEvent s_touch_queue[TOUCH_QUEUE_SIZE];
static uint32_t s_touch_read;
static uint32_t s_touch_write;
static CoreTouchOwner s_touch_owner;
static uint32_t s_touch_source_epoch;
static uint32_t s_touch_ui_epoch;
static S5UiHandle s_touch_source_hud = S5_UI_INVALID_HANDLE;
static S5UiHandle s_touch_ui_hud = S5_UI_INVALID_HANDLE;
static uint8_t s_touch_accepting;
static uint8_t s_touch_ui_down;
static uint8_t s_touch_cancel_pending;

static int core_touch_menu_open(void) {
    return s5_ui_is_open() || s5_ui_is_dialog_open();
}

static int core_touch_rear_lcd_active(void) {
    return !s_powering_off && S5_VAR_UI_DISPLAY_INDEX == 0u &&
           g_ui_diag.used_w == REAR_LCD_WIDTH && g_ui_diag.used_h == REAR_LCD_HEIGHT;
}

static int core_touch_route_active(S5UiHandle hud) {
    if (!core_touch_rear_lcd_active())
        return 0;
    int menu_open = core_touch_menu_open();
    return hud == S5_UI_INVALID_HANDLE ? menu_open
                                     : !menu_open && s5_is_live_shooting_view();
}

static void core_touch_cancel_queued(void) {
    s_touch_read = s_touch_write;
    s_touch_accepting = 0u;
    s_touch_cancel_pending = s_touch_ui_down;
}

/* Both this hook and the heartbeat run on uiTSK001. Defer callbacks until the
 * heartbeat, after the firmware has released the incoming message. */
static void core_touch_enqueue(uint8_t action, uint16_t x, uint16_t y) {
    uint32_t next = (s_touch_write + 1u) % TOUCH_QUEUE_SIZE;
    if (s_touch_read == next) {
        /* An incomplete gesture must never activate a menu item. */
        core_touch_cancel_queued();
        return;
    }
    s_touch_queue[s_touch_write] = (CoreTouchEvent){
        .epoch = s_touch_source_epoch,
        .hud = s_touch_source_hud,
        .x = x,
        .y = y,
        .action = action,
    };
    s_touch_write = next;
}

static void core_hook_touch_message(uint16_t *packet) {
    if (!packet) {
        s_next_touch_message(packet);
        return;
    }

    uint32_t phase = packet[4];
    uint32_t raw_x = packet[0];
    uint32_t raw_y = packet[1];
    int valid_point = raw_x < REAR_TOUCH_WIDTH && raw_y < REAR_TOUCH_HEIGHT;
    uint16_t x = (uint16_t)(raw_x * REAR_LCD_WIDTH / REAR_TOUCH_WIDTH);
    uint16_t y = (uint16_t)(raw_y * REAR_LCD_HEIGHT / REAR_TOUCH_HEIGHT);
    if (phase == REAR_TOUCH_DOWN && s_touch_source_hud != S5_UI_INVALID_HANDLE &&
        s_touch_read != s_touch_write) {
        /* Each HUD keeps one claimed DOWN. Discard stale queued contacts before
         * its hit test can claim a newer press, even at identical coordinates. */
        core_touch_cancel_queued();
    }
    int menu_open = !s_powering_off && core_touch_menu_open();
    if (phase == REAR_TOUCH_DOWN) {
        s_touch_owner = menu_open ? TOUCH_OWNER_MENU : TOUCH_OWNER_STOCK;
        s_touch_source_epoch = s5_ui_touch_epoch();
        s_touch_source_hud = S5_UI_INVALID_HANDLE;
        s_touch_accepting = 0u;
        if (valid_point && core_touch_rear_lcd_active()) {
            if (menu_open) {
                s_touch_accepting = 1u;
            } else {
                S5UiHandle hud = s5_ui_hud_touch_hit_test(x, y);
                if (hud >= 0) {
                    s_touch_owner = TOUCH_OWNER_HUD;
                    s_touch_source_hud = hud;
                    s_touch_accepting = 1u;
                }
            }
        }
    }

    CoreTouchOwner owner = s_touch_owner;
    int accepting = s_touch_accepting;
    if (phase == REAR_TOUCH_UP) {
        s_touch_owner = TOUCH_OWNER_NONE;
        s_touch_accepting = 0u;
    }
    if (owner == TOUCH_OWNER_STOCK || (owner == TOUCH_OWNER_NONE && !menu_open)) {
        s_next_touch_message(packet);
        return;
    }

    /* The owner chosen on DOWN keeps the entire contact, including a tail
     * moving outside a HUD or arriving after Luminol closes the interface. */
    s5_fw_ui_release_message(packet);
    if (owner == TOUCH_OWNER_NONE || !accepting)
        return;

    if (!valid_point || !core_touch_route_active(s_touch_source_hud) ||
        s_touch_source_epoch != s5_ui_touch_epoch()) {
        core_touch_cancel_queued();
        return;
    }
    switch (phase) {
    case REAR_TOUCH_DOWN: core_touch_enqueue(S5_UI_TOUCH_DOWN, x, y); break;
    case REAR_TOUCH_MOVE: core_touch_enqueue(S5_UI_TOUCH_MOVE, x, y); break;
    case REAR_TOUCH_UP:   core_touch_enqueue(S5_UI_TOUCH_UP, x, y);   break;
    default:             core_touch_cancel_queued();                       break;
    }
}

static void core_touch_cancel_ui(void) {
    if (s_touch_ui_down) {
        s_touch_ui_down = 0u;
        if (s_touch_ui_hud == S5_UI_INVALID_HANDLE)
            (void)s5_ui_handle_touch(S5_UI_TOUCH_CANCEL, 0, 0);
        else
            (void)s5_ui_handle_hud_touch(s_touch_ui_hud, S5_UI_TOUCH_CANCEL, 0, 0);
    }
}

static void core_touch_install(void) {
    if (!s5_ui_touch_heartbeat_ready()) {
        s5_log_str("[core] rear touch unavailable (UI heartbeat)\n");
        return;
    }
    /* Verified stock BL to 0x0686697C. An unknown callsite leaves stock touch
     * untouched even if its replacement bytes happen to encode another BL. */
    const volatile uint16_t *site = (const volatile uint16_t *)(uintptr_t)VA_UI_TOUCH_MESSAGE_CALL;
    if (site[0] != 0xF3F0u || site[1] != 0xFED6u) {
        s5_log_str("[core] rear touch unavailable (firmware fingerprint)\n");
        return;
    }
    if (s5_hook_bl(VA_UI_TOUCH_MESSAGE_CALL, (void *)core_hook_touch_message,
                   &s_touch_hook_id, (void **)&s_next_touch_message) != S5_HOOK_OK)
        s5_log_str("[core] rear touch hook unavailable\n");
}

static void core_touch_reset(void) {
    s_touch_hook_id = S5_HOOK_INVALID_ID;
    s_next_touch_message = 0;
    s_touch_read = s_touch_write = 0u;
    s_touch_owner = TOUCH_OWNER_NONE;
    s_touch_source_hud = s_touch_ui_hud = S5_UI_INVALID_HANDLE;
    s_touch_accepting = s_touch_ui_down = s_touch_cancel_pending = 0u;
}
#endif

void s5_core_drain_touch(void) {
#ifndef S5_HOST_TEST
    if (s_touch_hook_id == S5_HOOK_INVALID_ID ||
        (s_touch_read == s_touch_write && !s_touch_accepting &&
         !s_touch_ui_down && !s_touch_cancel_pending))
        return;

    if (!core_touch_rear_lcd_active() ||
        (s_touch_accepting && s_touch_owner != TOUCH_OWNER_NONE &&
         (!core_touch_route_active(s_touch_source_hud) ||
          s_touch_source_epoch != s5_ui_touch_epoch())))
        core_touch_cancel_queued();
    if (s_touch_cancel_pending) {
        s_touch_cancel_pending = 0u;
        core_touch_cancel_ui();
    }

    while (s_touch_read != s_touch_write) {
        CoreTouchEvent event = s_touch_queue[s_touch_read];
        s_touch_read = (s_touch_read + 1u) % TOUCH_QUEUE_SIZE;
        if (!core_touch_route_active(event.hud) || event.epoch != s5_ui_touch_epoch()) {
            core_touch_cancel_ui();
            continue;
        }
        if (event.action == S5_UI_TOUCH_DOWN) {
            core_touch_cancel_ui();
            s_touch_ui_epoch = event.epoch;
            s_touch_ui_hud = event.hud;
        } else if (!s_touch_ui_down || s_touch_ui_epoch != event.epoch ||
                   s_touch_ui_hud != event.hud) {
            continue;
        }
        if (event.action == S5_UI_TOUCH_UP)
            s_touch_ui_down = 0u;
        int handled = event.hud == S5_UI_INVALID_HANDLE
                    ? s5_ui_handle_touch(event.action, event.x, event.y)
                    : s5_ui_handle_hud_touch(event.hud, event.action, event.x, event.y);
        if (event.action == S5_UI_TOUCH_DOWN)
            s_touch_ui_down = handled != 0;
    }
#endif
}

/* Intercept 0x0644F9BE (s5_fw_power_off_dram_sleep):
 * On DC-S5 power-switch OFF with battery inserted, firmware enters LPDDR4 self-refresh via
 * 10_dram_sleep(1), and 02_loader3 (+0x5EC6) skips reloading 03_program from NAND on the next
 * power-ON. Tear down all dynamic hooks (restoring 03_program/05_postboot1/07_postboot3 to stock
 * and restoring Stage-1 BL callsites) and clear env->loaded = 0 in pure RAM (zero SD I/O) so
 * Stage-1 automatically reloads updated S5_DK.BIN + LIST.TXT + .s5p plugins on next power-ON! */
static void core_hook_power_off(void) {
    void (*orig_tramp)(void) = s_next_power_off;
    if (__sync_lock_test_and_set(&s_powering_off, 1u) == 0u) {
        s5_log_str("[core] pwr_off -> unload for warm-boot reload\n");
        s5_net_prepare_shutdown();
        s5_devlink_shutdown();
        s5_ui_shutdown();
        s5_plugin_deinit_all();
        s5_net_shutdown();
        s5_key_shutdown();
        s5_photo_shutdown();
        s5_hook_remove_all();
#ifndef S5_HOST_TEST
        core_touch_reset();
#endif
        s5_heap_shutdown();
        s_hk_power_off = S5_HOOK_INVALID_ID;
        s_next_power_off = 0;

        volatile S5BootstrapEnv *env = s_boot_env
            ? s_boot_env
            : (volatile S5BootstrapEnv *)(uintptr_t)S5_BOOT_ENV_ADDR;
        if (env && env->magic == S5_DK_ENV_MAGIC) {
            env->loaded         = 0u;
            env->probe_attempts = 0u;
            env->load_err       = S5_LOAD_OK;
            __asm__ volatile("dmb sy" ::: "memory");
            s5_dcache_clean((uint32_t)(uintptr_t)env, (uint32_t)sizeof(S5BootstrapEnv));
        }
        /* 0x0644F9BE is now restored to stock bytes with 4-core I-Cache synced: call stock directly */
        ((void (*)(void))(uintptr_t)(VA_POWER_OFF_DRAM_SLEEP | 1u))();
        return;
    }
    if (orig_tramp) orig_tramp();
}

int core_shutdown(void) {
    s5_net_prepare_shutdown();
    s5_devlink_shutdown();
    s5_ui_shutdown();
    s5_plugin_deinit_all();
    s5_net_shutdown();
    s5_key_shutdown();
    s5_photo_shutdown();
    s5_hook_remove_all();
#ifndef S5_HOST_TEST
    core_touch_reset();
#endif
    s5_heap_shutdown();
    s_hk_power_off = S5_HOOK_INVALID_ID;
    s_next_power_off = 0;
    return (int)s5_hook_active_count();
}

/* Safe cold reboot: flush KV, deinit plugins, disable Linux net bridge, tear down hooks,
 * clear SRAM warm-boot flag (0x70029CF4 = 0), then invoke native 0x06878F74. */
static void core_cold_reboot(void) {
    if (__sync_lock_test_and_set(&s_powering_off, 1u) != 0u) return;
    s5_log_str("[core] cold_reboot requested\n");
    (void)s5_ui_cfg_save();
    (void)s5_kv_flush();
    s5_net_prepare_shutdown();
    s5_devlink_shutdown();
    s5_ui_shutdown();
    s5_plugin_deinit_all();
    s5_net_shutdown();
    s5_key_shutdown();
    s5_photo_shutdown();
    s5_hook_remove_all();
#ifndef S5_HOST_TEST
    core_touch_reset();
#endif
    s5_heap_shutdown();
    s_hk_power_off = S5_HOOK_INVALID_ID;
    s_next_power_off = 0;
#ifndef S5_HOST_TEST
    volatile uint8_t *warm_flag = (volatile uint8_t *)(uintptr_t)0x70029CF4u;
    *warm_flag = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
#endif
    s5_fw_hw_reboot();
}

static void core_append_str(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (*s && *pos + 1u < cap) buf[(*pos)++] = *s++;
    buf[*pos] = '\0';
}

static void core_append_hex8(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    static const char HEX[] = "0123456789ABCDEF";
    for (int sh = 28; sh >= 0 && *pos + 1u < cap; sh -= 4)
        buf[(*pos)++] = HEX[(v >> sh) & 0xFu];
    buf[*pos] = '\0';
}

static void core_write_diag_log(volatile S5BootstrapEnv *env) {
    char log[224];
    uint32_t pos = 0u;
    volatile S5BootGuard *bg = (volatile S5BootGuard *)(uintptr_t)S5_BOOT_GUARD_ADDR;
    uint32_t boots = (bg->magic == S5_BOOT_GUARD_MAGIC) ? bg->total_boots : 0u;
    core_append_str(log, &pos, sizeof(log), "S5_CORE_V3_UI_OK\n");
    core_append_str(log, &pos, sizeof(log), "drv=");
    log[pos++] = (env->drive_idx == 0u) ? 'A' : 'B';
    core_append_str(log, &pos, sizeof(log), " bt=");
    core_append_hex8(log, &pos, sizeof(log), boots);
    core_append_str(log, &pos, sizeof(log), " po=");
    log[pos++] = (s_hk_power_off != S5_HOOK_INVALID_ID) ? '1' : '0';
    core_append_str(log, &pos, sizeof(log), " plg=");
    core_append_hex8(log, &pos, sizeof(log), (uint32_t)g_core_state.plugins_loaded);
    core_append_str(log, &pos, sizeof(log), " hk=");
    core_append_hex8(log, &pos, sizeof(log), s5_hook_active_count());
    core_append_str(log, &pos, sizeof(log), " ui=");
    core_append_hex8(log, &pos, sizeof(log), g_ui_state.item_count);
    core_append_str(log, &pos, sizeof(log), " pb1=");
    core_append_hex8(log, &pos, sizeof(log), *(const volatile uint32_t *)(uintptr_t)0x073636F2u);
    core_append_str(log, &pos, sizeof(log), " om=");
    core_append_hex8(log, &pos, sizeof(log), *(const volatile uint32_t *)(uintptr_t)0x0685942Au);
    core_append_str(log, &pos, sizeof(log), "\n");
    const char *lp = (env->drive_idx == 0u) ? "A:\\S5_DK.LOG" : "B:\\S5_DK.LOG";
    (void)s5_file_write_all(lp, log, pos);
}

__attribute__((section(".text.s5_devkit_main")))
int s5_devkit_main(volatile S5BootstrapEnv *env) {
    if (!env || env->magic != S5_DK_ENV_MAGIC || env->abi_major != S5_DK_ABI_MAJOR)
        return -1;

    s_boot_env       = env;
    s_powering_off   = 0u;
    s_hk_power_off   = S5_HOOK_INVALID_ID;
    s_next_power_off = 0;

    s5_hook_init();
    s5_ui_init();
    s5_kv_init(env->drive_idx);
    s5_heap_init();
    s5_photo_init();
    s5_key_init();
    s5_net_init();
    s5_plugin_mgr_init(&g_core_api);

    g_core_state.magic = CORE_MAGIC;
    g_core_state.init_count++;

    /* Built-in runtime safety self-checks */
    S5HookId tmp_id = S5_HOOK_INVALID_ID;
    void *tmp_next = 0;
    g_core_state.rc_unsafe_pcrel  = s5_hook_inline(VA_UNSAFE_PCREL_SITE, (void *)dummy_stub, &tmp_id, &tmp_next);
    g_core_state.rc_ch4_firewall  = s5_hook_inline(VA_CH4_PROTECTED,     (void *)dummy_stub, &tmp_id, &tmp_next);
    g_core_state.rc_gate_firewall = s5_hook_inline(VA_SAFE_UPDATER_GATE, (void *)dummy_stub, &tmp_id, &tmp_next);

    /* 0B. Install USB-C PTP DevLink hook BEFORE plugins so DevLink always anchors the
     *     bottom of any chained 0x07F6943E PTP plugin hook and self-heals via poll. */
    s5_devlink_init();

    /* 1. Load ONLY plugins explicitly listed in A:\MODS\LIST.TXT in exact order!
     *    Each plugin's s5_plugin_init(api) registers its hooks AND UI widgets/pages/HUDs. */
    g_core_state.plugins_loaded = s5_plugin_mgr_load_list();

    /* 2. Append built-in system tail items (Overlay Mode, Loaded Plugins, Save & Exit)
     *    and auto-restore saved TLV config (A:\S5_DEVKIT.CFG). */
    s5_ui_finalize_boot();

    /* 3. Install pure-C dynamic UI hooks (Online Manual 0x0685942A, 4-way phys key
     *    anti-penetration, soft key, poll ticker, eglSwapBuffers, & self-healing postboot1). */
    s5_ui_install_hooks();
#ifndef S5_HOST_TEST
    core_touch_install();
#endif

    /* 4. Install tail power-off / dram_sleep teardown hook (0x0644F9BE) so warm reboots
     *    (power switch OFF -> ON without pulling battery) cleanly unload hooks & reload SD! */
    (void)s5_hook_inline(VA_POWER_OFF_DRAM_SLEEP, (void *)core_hook_power_off,
                         &s_hk_power_off, (void **)&s_next_power_off);

    g_core_state.ui_item_count = g_ui_state.item_count;
    g_core_state.ui_page_count = g_ui_state.page_count;
    g_core_state.ui_hud_count  = g_ui_state.hud_count;

    s5_log_str("[core_v3+ui] ready\n");
    core_write_diag_log(env);
    return 0;
}
