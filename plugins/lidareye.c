/* LidarEye Plugin: lidareye.s5p (strict FAT32 8.3)
 *
 * [UNSTABLE / EXPERIMENTAL TEST BUILD — 不稳定测试版]
 * Verified in Cortex-A7 QEMU against stock MC801 V2.90 binaries, but NOT yet
 * validated on real camera hardware with a physical DJI LiDAR Range Finder.
 *
 * Unlocks Panasonic Lumix DC-S5D's DJI LiDAR Range Finder USB-C PTP focus control
 * on hardware-identical DC-S5 (MC801 V2.90) bodies with ZERO NAND/EEPROM writes:
 *
 *   1. Bypasses the sole S5D firmware gate in 09_postboot5.bin @ 0x07F60C80..0x07F60C96:
 *        - Stock 0x07F60C68 (called solely from 0x07F6163E under PTP Vendor Opcode 0x9416)
 *          rejects PTP command IDs 0x03010031 & 0x03010032 unless:
 *            get_dest() in {0x131, 0x107} && *(uint16_t *)0x062B5C00 == 2
 *        - Hook 0x07F6163E (BL 0x07F60C68) via Luminol's chained BL hook engine so:
 *            0x03010031 (4B LE u32) -> {cat=4, cmd=0x68} -> 0x065D2710 -> 0x0667C9DC
 *            0x03010032 (8B LE 2xu32) -> {cat=4, cmd=0x69} -> 0x065D2710 -> 0x0667CA24
 *          are dispatched straight into stock 03_program.bin (which has ZERO S5D checks
 *          inside cmd 0x68 / 0x69; requires lens attached + MF mode + lens ready).
 *        - Records real-time packet counters, parameters, and return codes in Luminol UI.
 *
 *   2. Optional, EEPROM-safe USB-C + PTP "DC-S5D" model spoofing (ZERO writes to eep_fix):
 *        - Redirects ONLY the 5 literal-pool string pointers inside 09_postboot5.bin RAM
 *          (0x07F70134, 0x07F74174, 0x07F80768, 0x07F80C5C, 0x07F810A0) to a read-only
 *          64-byte shadow block {"Panasonic", "DC-S5D"} so USB String Descriptor iProduct
 *          and all 3 PTP GetDeviceInfo responses report "DC-S5D" with exact length parity.
 *        - Live eep_fix (0x0631C000) and eep_ow_a (0x062B5C00) remain 100% untouched:
 *          EVF init (0x0648E036), 5 GHz Wi-Fi (0x07F525C8), official menus, EXIF, and
 *          Safe-Updater Phase C calibration preservation are completely unaffected.
 *
 *   3. Hot-unload & warm-reboot safe:
 *        - Registers api->register_deinit() AND hooks 0x0644F9BE (dram_sleep power-off)
 *          ahead of Core teardown to restore all 5 literal-pool words and BL hook byte-for-byte.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_LEYE               0x4559454Cu /* "LEYE" */
#define VA_POWER_OFF_DRAM_SLEEP   0x0644F9BEu
#define VA_UITSK_HEARTBEAT_BL     0x06475E62u
#define VA_RTOS_SYSTIM_MS         0x08AB6394u

/* Verified MC801 V2.90 03_program.bin & EEPROM RAM addresses */
#define VA_CAM_CTL_DISPATCH       0x065D2710u /* Target of 05_postboot1 stub 0x07311CF0 */
#define VA_EEP_OW_S5D_FLAG        0x062B5C00u /* uint16_t: 0=S5, 2=S5D */
#define VA_EEP_OW_DEST_CODE       0x062B5C28u /* uint16_t: region/destination code */
#define VA_EEP_FIX_MFG            0x0631C000u /* "Panasonic\0" (32 B) */
#define VA_EEP_FIX_MODEL          0x0631C020u /* "DC-S5\0"     (32 B) */

/* Verified MC801 V2.90 09_postboot5.bin (base 0x07F07000) LiDAR PTP hook & anchors */
#define VA_PB5_LIDAR_CALLSITE     0x07F6163Eu /* Sole caller of 0x07F60C68 */
#define PB5_LIDAR_CALLSITE_STOCK  0xFB13F7FFu /* Thumb-2: bl #0x07F60C68 */
#define VA_PB5_LIDAR_FUNC         0x07F60C68u
#define PB5_LIDAR_FUNC_STOCK      0x43F0E92Du /* push.w {r4-r8, sb, lr} */
#define VA_PB5_LIDAR_GATE_BL      0x07F60C80u
#define PB5_LIDAR_GATE_BL_STOCK   0xD7E8F7B0u /* bl #0x07311C54 (get_dest) */
#define VA_PB5_LIDAR_LIT_FLAG     0x07F60F54u /* literal pool: 0x062B5C00 */
#define VA_PB5_LIDAR_LIT_NEG31    0x07F60F58u /* literal pool: 0xFCFEFFCF (-(0x03010031)) */

/* All 5 literal-pool pointers in 09_postboot5.bin that read 0x0631C000 / 0x0631C020 */
#define VA_PB5_LIT_PTP_MFG_BASE   0x07F70134u /* stock 0x0631C000 (0x07F6FD30/FDA0/FDC4) */
#define VA_PB5_LIT_USB_MODEL      0x07F74174u /* stock 0x0631C020 (0x07F73F36 iProduct; -0x20 iMfg) */
#define VA_PB5_LIT_DEVINFO1_MODEL 0x07F80768u /* stock 0x0631C020 (0x07F804D8 GetDeviceInfo #1) */
#define VA_PB5_LIT_DEVINFO2_MODEL 0x07F80C5Cu /* stock 0x0631C020 (0x07F808C6 GetDeviceInfo #2) */
#define VA_PB5_LIT_DEVINFO3_MODEL 0x07F810A0u /* stock 0x0631C020 (0x07F80C9E GetDeviceInfo #3) */

/* PTP 0x9416 LiDAR direct-focus command IDs and internal cat=4 IDs */
#define PTP_CMD_LIDAR_FOCUS_1     0x03010031u /* 1x uint32_t -> cat=4, cmd=0x68 (0x0667C9DC) */
#define PTP_CMD_LIDAR_FOCUS_2     0x03010032u /* 2x uint32_t -> cat=4, cmd=0x69 (0x0667CA24) */
#define CAM_CTL_CAT_FOCUS         4u
#define CAM_CTL_CMD_LIDAR_1       0x68u
#define CAM_CTL_CMD_LIDAR_2       0x69u

typedef int  (*lidar_ptp_fn)(uint32_t ptp_id, const uint8_t *payload, uint32_t payload_len);
typedef int  (*cam_ctl_fn)(const uint32_t *hdr, const void *data, uint32_t len);
typedef void (*power_off_fn)(void);

/* Read-only 64-byte shadow eep_fix model block in plugin RAM (never mutates 0x0631C000!) */
static const uint8_t s_fake_model_blk[64] __attribute__((aligned(4))) = {
    /* +0x00 (32 B): Manufacturer — identical to stock 0x0631C000 */
    'P','a','n','a','s','o','n','i','c', 0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
    /* +0x20 (32 B): Model — "DC-S5D\0" (zero-padded for 26-byte copy in 0x07F6FDA0) */
    'D','C','-','S','5','D', 0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
};

typedef struct {
    uint32_t lit_addr;
    uint32_t stock_val;
    uint32_t blk_off; /* 0 for 0x0631C000, 0x20 for 0x0631C020 */
} ModelLitSlot;

static const ModelLitSlot k_model_lit_slots[5] = {
    { VA_PB5_LIT_PTP_MFG_BASE,   VA_EEP_FIX_MFG,   0x00u },
    { VA_PB5_LIT_USB_MODEL,      VA_EEP_FIX_MODEL, 0x20u },
    { VA_PB5_LIT_DEVINFO1_MODEL, VA_EEP_FIX_MODEL, 0x20u },
    { VA_PB5_LIT_DEVINFO2_MODEL, VA_EEP_FIX_MODEL, 0x20u },
    { VA_PB5_LIT_DEVINFO3_MODEL, VA_EEP_FIX_MODEL, 0x20u },
};

/* ============================================================================
 * Relocatable Plugin State (.bss — zero heap, zero external libc deps)
 * ============================================================================ */
static const S5CoreApi *s_api            = 0;
static S5HookId         s_hk_lidar       = S5_HOOK_INVALID_ID;
static lidar_ptp_fn     s_next_lidar     = 0;
static S5HookId         s_hk_power_off   = S5_HOOK_INVALID_ID;
static power_off_fn     s_next_power_off = 0;
static S5HookId         s_hk_hb          = S5_HOOK_INVALID_ID;
static void           (*s_next_hb)(void) = 0;
static uint32_t         s_last_hb_ms     = 0u;

/* User switches (persisted via Luminol unified A/B KV) */
static int32_t          s_enable_lidar   = 1; /* Unlock PTP 0x03010031 / 0x03010032 */
static int32_t          s_spoof_s5d      = 1; /* Report "DC-S5D" over USB iProduct + PTP GetDeviceInfo */

/* Runtime mount & spoof readback state */
static uint8_t          s_pb5_hooked     = 0u;
static uint8_t          s_anchors_ok     = 0u; /* 0..4 */
static uint8_t          s_spoof_applied  = 0u; /* 0..5 slots active */
static uint8_t          s_deinited       = 0u;

/* Live LiDAR PTP telemetry (observable in Luminol UI & DevLink MEM_READ) */
static uint32_t         s_cmd31_hits     = 0u;
static uint32_t         s_cmd32_hits     = 0u;
static uint32_t         s_last_p0        = 0u;
static uint32_t         s_last_p1        = 0u;
static int32_t          s_last_cam_rc    = -1; /* -1=none yet, 0=OK, 2=INVAL, 5=NOT_MF/NOT_READY */
static uint16_t         s_last_cmd_id    = 0u;

static int wr_u32_data_verified(uint32_t va, uint32_t val) {
    s5_mmio_wr32(va, val);
    s5_dmb_sy();
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(va, 4u);
    return (s5_mmio_rd32(va) == val) ? 1 : 0;
}

/* ============================================================================
 * 09_postboot5.bin Anchor Verification, LiDAR Hook, & Model Literal Spoofing
 * ============================================================================ */

static uint8_t eye_verify_pb5_anchors(void) {
    uint8_t ok = 0u;
    if (s5_mmio_rd32(VA_PB5_LIDAR_FUNC)      == PB5_LIDAR_FUNC_STOCK)    ok++;
    if (s5_mmio_rd32(VA_PB5_LIDAR_GATE_BL)   == PB5_LIDAR_GATE_BL_STOCK) ok++;
    if (s5_mmio_rd32(VA_PB5_LIDAR_LIT_FLAG)  == VA_EEP_OW_S5D_FLAG)      ok++;
    if (s5_mmio_rd32(VA_PB5_LIDAR_LIT_NEG31) == 0xFCFEFFCFu)             ok++;
    s_anchors_ok = ok;
    return ok;
}

static uint32_t eye_fake_addr_for_slot(uint32_t idx) {
    return (uint32_t)(uintptr_t)&s_fake_model_blk[k_model_lit_slots[idx].blk_off];
}

static void eye_apply_model_spoof(int enable) {
    uint32_t n = (uint32_t)(sizeof(k_model_lit_slots) / sizeof(k_model_lit_slots[0]));

    if (eye_verify_pb5_anchors() != 4u) {
        s_spoof_applied = 0u;
        return;
    }

    /* Pre-check ALL 5 literal-pool words before mutating any of them */
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t cur  = s5_mmio_rd32(k_model_lit_slots[i].lit_addr);
        uint32_t fake = eye_fake_addr_for_slot(i);
        if (cur != k_model_lit_slots[i].stock_val && cur != fake) {
            if (!enable) s_spoof_applied = 0u;
            return;
        }
    }

    if (enable && s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)s_fake_model_blk, (uint32_t)sizeof(s_fake_model_blk));

    uint8_t active = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t target = enable ? eye_fake_addr_for_slot(i) : k_model_lit_slots[i].stock_val;
        if (wr_u32_data_verified(k_model_lit_slots[i].lit_addr, target) && enable)
            active++;
    }
    s_spoof_applied = enable ? active : 0u;
}

/* Chained BL replacement for 09_postboot5 @ 0x07F6163E (bl 0x07F60C68).
 * Exact stock semantics of 0x07F60C68 without the S5D EEPROM/dest gate at 0x07F60C80..0x07F60C96. */
static int eye_hook_lidar_ptp(uint32_t ptp_id, const uint8_t *payload, uint32_t payload_len) {
    if (!s_enable_lidar)
        return s_next_lidar ? s_next_lidar(ptp_id, payload, payload_len) : 0;

    uint32_t cmd_id = 0u;
    uint32_t need_bytes = 0u;
    if (ptp_id == PTP_CMD_LIDAR_FOCUS_1) {
        cmd_id = CAM_CTL_CMD_LIDAR_1;
        need_bytes = 4u;
        s_cmd31_hits++;
    } else if (ptp_id == PTP_CMD_LIDAR_FOCUS_2) {
        cmd_id = CAM_CTL_CMD_LIDAR_2;
        need_bytes = 8u;
        s_cmd32_hits++;
    } else {
        return s_next_lidar ? s_next_lidar(ptp_id, payload, payload_len) : 0;
    }

    if (!payload || payload_len < need_bytes) {
        s_last_cmd_id = (uint16_t)cmd_id;
        s_last_cam_rc = 2; /* Invalid parameter length */
        return 0;
    }

    uint32_t params[2] = { 0u, 0u };
    params[0] = s5_rd_u32le(payload);
    if (need_bytes == 8u)
        params[1] = s5_rd_u32le(payload + 4u);

    uint32_t msg_hdr[2] = { CAM_CTL_CAT_FOCUS, cmd_id };
    cam_ctl_fn dispatch = (cam_ctl_fn)(uintptr_t)(VA_CAM_CTL_DISPATCH | 1u);
    int rc = dispatch(msg_hdr, params, need_bytes);

    s_last_cmd_id = (uint16_t)cmd_id;
    s_last_p0     = params[0];
    s_last_p1     = params[1];
    s_last_cam_rc = (int32_t)rc;
    return (rc == 0) ? 1 : 0;
}

static void eye_ensure_pb5_ready(void) {
    if (!s_api || s_deinited) return;
    if (eye_verify_pb5_anchors() != 4u) return;

    /* Install BL hook at 0x07F6163E once stock instruction is resident in RAM */
    if (!s_pb5_hooked && s5_mmio_rd32(VA_PB5_LIDAR_CALLSITE) == PB5_LIDAR_CALLSITE_STOCK) {
        if (s_api->hook_bl(VA_PB5_LIDAR_CALLSITE, (void *)eye_hook_lidar_ptp,
                           &s_hk_lidar, (void **)&s_next_lidar) == S5_HOOK_OK) {
            s_pb5_hooked = 1u;
            s_api->log_str("[lidareye] 09_postboot5 LiDAR PTP hook active @ 0x07F6163E\n");
        }
    }

    /* Synchronize 5 USB/PTP model literal-pool pointers with current toggle */
    eye_apply_model_spoof(s_spoof_s5d ? 1 : 0);
}

/* ============================================================================
 * Lifecycle Teardown (DevLink Hot-Unload deinit + Warm-Reboot dram_sleep)
 * ============================================================================ */

static void eye_hook_heartbeat(void) {
    if (!s_deinited && (!s_pb5_hooked || (s_spoof_s5d && s_spoof_applied != 5u))) {
        uint32_t now = *(const volatile uint32_t *)(uintptr_t)VA_RTOS_SYSTIM_MS;
        if (now == 0u || s_last_hb_ms == 0u || (uint32_t)(now - s_last_hb_ms) >= 500u) {
            s_last_hb_ms = now;
            eye_ensure_pb5_ready();
        }
    }
    if (s_next_hb) s_next_hb();
}

static void eye_restore_all(void) {
    s_deinited = 1u;
    eye_apply_model_spoof(0);
    int removed = 0;
    if (s_api && s_hk_hb != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_hk_hb);
        s_hk_hb   = S5_HOOK_INVALID_ID;
        s_next_hb = 0;
        removed = 1;
    }
    if (s_api && s_hk_lidar != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(s_hk_lidar);
        s_hk_lidar   = S5_HOOK_INVALID_ID;
        s_next_lidar = 0;
        removed = 1;
    }
    s_pb5_hooked = 0u;
    if (removed && s_api && s_api->yield_ms)
        s_api->yield_ms(40u);
}

static void eye_hook_power_off(void) {
    power_off_fn next_fn = s_next_power_off;
    eye_restore_all();
    if (next_fn) next_fn();
}

/* ============================================================================
 * Luminol Declarative UI Callbacks ("LidarEye")
 * ============================================================================ */

static int32_t eye_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void eye_set_lidar(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    eye_ensure_pb5_ready();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_invalidate();
        if (!v)
            s_api->ui_toast("已恢复原厂 S5 PTP 行为", 1500u);
        else if (s_pb5_hooked)
            s_api->ui_toast("LidarEye 对焦通道已开启", 1500u);
        else
            s_api->ui_toast("已开启(等待 PB5 加载)", 1600u);
    }
}

static void eye_set_spoof(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    eye_ensure_pb5_ready();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_invalidate();
        if (!v)
            s_api->ui_toast("已还原DC-S5(重插USB生效)", 1600u);
        else if (s_spoof_applied == 5u)
            s_api->ui_toast("DC-S5D 伪装开(重插USB生效)", 1600u);
        else
            s_api->ui_toast("伪装待PB5就绪(锚点未齐)", 1700u);
    }
}

static void eye_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    /* Self-heal lazily if 09_postboot5 finished DMA loading after s5_plugin_init */
    if (!s_pb5_hooked || (s_spoof_s5d && s_spoof_applied != 5u))
        eye_ensure_pb5_ready();

    if (!s_pb5_hooked) {
        s5_str_append(buf, &pos, cap, "待PB5就绪 锚点");
        s5_str_append_u32(buf, &pos, cap, s_anchors_ok);
        s5_str_append(buf, &pos, cap, "/4");
        return;
    }

    s5_str_append(buf, &pos, cap, s_enable_lidar ? "通道开 " : "通道关 ");
    if (s_spoof_s5d && s_spoof_applied == 5u) {
        s5_str_append(buf, &pos, cap, "S5D(5/5)");
    } else if (s_spoof_s5d) {
        s5_str_append(buf, &pos, cap, "伪装");
        s5_str_append_u32(buf, &pos, cap, s_spoof_applied);
        s5_str_append(buf, &pos, cap, "/5");
    } else {
        s5_str_append(buf, &pos, cap, "原厂DC-S5");
    }
}

static void eye_fmt_telemetry(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    s5_str_append(buf, &pos, cap, "31:");
    s5_str_append_u32(buf, &pos, cap, s_cmd31_hits);
    s5_str_append(buf, &pos, cap, " 32:");
    s5_str_append_u32(buf, &pos, cap, s_cmd32_hits);
    s5_str_append(buf, &pos, cap, " rc=");
    if (s_last_cam_rc < 0) {
        s5_str_append(buf, &pos, cap, "-");
    } else {
        s5_str_append_u32(buf, &pos, cap, (uint32_t)s_last_cam_rc);
    }
}

static void eye_fmt_last_params(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    if (s_last_cmd_id == 0u) {
        uint16_t flg  = s5_mmio_rd16(VA_EEP_OW_S5D_FLAG);
        uint16_t dest = s5_mmio_rd16(VA_EEP_OW_DEST_CODE);
        s5_str_append(buf, &pos, cap, "无包 F=");
        s5_str_append_u32(buf, &pos, cap, flg);
        s5_str_append(buf, &pos, cap, " D=0x");
        s5_str_append_hex16(buf, &pos, cap, dest);
        return;
    }

    s5_str_append(buf, &pos, cap, "0x");
    s5_str_append_hex32(buf, &pos, cap, s_last_p0);
    if (s_last_cmd_id == CAM_CTL_CMD_LIDAR_2) {
        s5_str_append(buf, &pos, cap, " / ");
        s5_str_append_hex32(buf, &pos, cap, s_last_p1);
    }
}

static void eye_fmt_version(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    s5_str_append(buf, &pos, cap, "不稳定测试版(待实机验证)");
}

static void eye_act_reset_recheck(void *ctx) {
    (void)ctx;
    s_cmd31_hits  = 0u;
    s_cmd32_hits  = 0u;
    s_last_p0     = 0u;
    s_last_p1     = 0u;
    s_last_cam_rc = -1;
    s_last_cmd_id = 0u;
    eye_ensure_pb5_ready();
    if (s_api) {
        s_api->ui_invalidate();
        if (s_pb5_hooked)
            s_api->ui_toast("遥测已清零，LidarEye 通道就绪", 1500u);
        else
            s_api->ui_toast("等待 09_postboot5 就绪", 1500u);
    }
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    s_api           = api;
    s_deinited      = 0u;
    s_enable_lidar  = 1;
    s_spoof_s5d     = 1;
    s_pb5_hooked    = 0u;
    s_spoof_applied = 0u;
    s_last_cam_rc   = -1;

    /* Pre-load persisted toggle values BEFORE touching 09_postboot5 literals so
     * a user who disabled DC-S5D spoofing never gets transient spoof on boot. */
    if (api->kv_open_self && api->kv_get_i32) {
        S5KvHandle kv = api->kv_open_self();
        if (kv != S5_KV_INVALID_HANDLE) {
            int32_t v = 0;
            if (api->kv_get_i32(kv, "_ui.1", &v) == S5_KV_OK)
                s_enable_lidar = v ? 1 : 0;
            if (api->kv_get_i32(kv, "_ui.2", &v) == S5_KV_OK)
                s_spoof_s5d = v ? 1 : 0;
        }
    }

    /* 1. Register DevLink hot-unload teardown + dram_sleep warm-reboot teardown */
    if (api->struct_size >= (uint32_t)(offsetof(S5CoreApi, register_deinit) + sizeof(api->register_deinit)) &&
        api->register_deinit) {
        (void)api->register_deinit(eye_restore_all);
    }
    (void)api->hook_inline(VA_POWER_OFF_DRAM_SLEEP, (void *)eye_hook_power_off,
                           &s_hk_power_off, (void **)&s_next_power_off);

    /* 2. Attach 09_postboot5 LiDAR PTP hook & optional DC-S5D model literal spoof */
    eye_ensure_pb5_ready();

    /* 2B. Lazy heartbeat mount in case 09_postboot5 arrives after s5_plugin_init() */
    (void)api->hook_bl(VA_UITSK_HEARTBEAT_BL, (void *)eye_hook_heartbeat,
                       &s_hk_hb, (void **)&s_next_hb);

    /* 3. Register Luminol L1 tab ("LidarEye") */
    S5UiHandle l1 = api->ui_add_l1_tab("LidarEye", FOURCC_LEYE);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[7] = {
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "LiDAR对焦通道",
            .ctx = &s_enable_lidar, .get_val = eye_get_i32, .set_val = eye_set_lidar,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 2u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "伪装DC-S5D型号",
            .ctx = &s_spoof_s5d, .get_val = eye_get_i32, .set_val = eye_set_spoof,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "通道与伪装状态",
            .format_val = eye_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 4u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "雷达指令遥测",
            .format_val = eye_fmt_telemetry,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "最近对焦参数",
            .format_val = eye_fmt_last_params,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 6u, .kind = S5_UI_ACTION,
            .label = "清零遥测并重检",
            .on_action = eye_act_reset_recheck,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 7u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_DISABLED,
            .label = "版本与状态",
            .format_val = eye_fmt_version,
        },
    };

    for (uint32_t i = 0u; i < 7u; ++i) {
        if (api->ui_register_item(l1, &items[i]) < 0)
            return -11;
    }

    api->trace_push('E');
    api->log_str("[lidareye] LidarEye [UNSTABLE/TEST] ready (0x03010031/32 + EEPROM-safe DC-S5D spoof)\n");
    return 0;
}
