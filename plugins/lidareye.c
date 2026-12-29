/* LidarEye Plugin: lidareye.s5p (strict FAT32 8.3)
 *
 * [HARDWARE-VERIFIED on DC-S5 (MC801 V2.90) + DJI Focus Pro LiDAR]
 * Verified both in Cortex-A7 QEMU and on real Panasonic Lumix DC-S5 hardware
 * (body=0x0290, dest=0x0131, 0x062B5C00=0x0001) driving a physical DJI Focus Pro
 * LiDAR over USB-C (37,500+ live 0x03010031 focus packets, cam_ctl rc=0 / PTP OK).
 *
 * Unlocks Panasonic Lumix DC-S5D's DJI LiDAR Range Finder USB-C PTP focus control
 * on hardware-identical DC-S5 (MC801 V2.90) bodies with ZERO NAND/EEPROM writes:
 *
 *   1. Bypasses the sole S5D firmware gate in 09_postboot5.bin @ 0x07F60C80..0x07F60C96:
 *        - Stock 0x07F60C68 (called solely from 0x07F6163E under PTP Vendor Opcode 0x9416)
 *          rejects PTP command IDs 0x03010031 & 0x03010032 unless:
 *            get_dest() in {0x131, 0x107} && *(uint16_t *)0x062B5C00 == 2
 *          (stock DC-S5 reads 0x0001 on real hardware; 0x0002 = DC-S5D).
 *        - Hook 0x07F6163E (BL 0x07F60C68) via Luminol's chained BL hook engine so:
 *            0x03010031 (4B LE u32) -> {cat=4, cmd=0x68} -> 0x065D2710 -> 0x0667C9DC
 *            0x03010032 (8B LE 2xu32) -> {cat=4, cmd=0x69} -> 0x065D2710 -> 0x0667CA24
 *          are dispatched straight into stock 03_program.bin (which has ZERO S5D checks
 *          inside cmd 0x68 / 0x69; requires lens attached + MF mode + lens ready).
 *        - Supports signed distance offset calibration (-1000..+1000, clamped >= 1) on
 *          0x03010031 to compensate for physical LiDAR-to-sensor-plane mounting offset,
 *          adjustable both in the Luminol UI (KV-persisted) and live via AF-ON + Rear
 *          Dial (+/-1) / Front Dial (+/-10) in Live View with translucent toast feedback.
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
 *        - Implements ABI v3 on_deinit(UNLOAD & POWER_OFF) to unregister the S5KeySvc
 *          dial hook and restore all 5 literal-pool words atomically; Core reclaims
 *          timers and the 0x07F6163E BL hook cleanly.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_LEYE               0x4559454Cu /* "LEYE" */

/* Verified MC801 V2.90 03_program.bin & EEPROM RAM addresses */
#define VA_CAM_CTL_DISPATCH       0x065D2710u /* Target of 05_postboot1 stub 0x07311CF0 */
#define VA_EEP_OW_S5D_FLAG        0x062B5C00u /* uint16_t: 0/1=S5 (1 verified on HW), 2=S5D */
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

/* Signed distance offset calibration limits & dial masks (B1: Front L/R = 0x03, Rear L/R = 0x0C) */
#define EYE_OFFSET_MIN            (-1000)
#define EYE_OFFSET_MAX            (1000)
#define EYE_DIAL_B1_MASK          0x0000000Fu
#define EYE_DIAL_FRONT_L_BIT      0x00000001u
#define EYE_DIAL_FRONT_R_BIT      0x00000002u
#define EYE_DIAL_REAR_L_BIT       0x00000004u
#define EYE_DIAL_REAR_R_BIT       0x00000008u

static const S5TrEntry k_eye_tr[] = {
    TRANSLATION("eye.build",             S5_LANG_EN, "Build Status"),
    TRANSLATION("eye.build",             S5_LANG_ZH, "版本与状态"),
    TRANSLATION("eye.ch_off",            S5_LANG_EN, "Ch:OFF "),
    TRANSLATION("eye.ch_off",            S5_LANG_ZH, "通道关 "),
    TRANSLATION("eye.ch_on",             S5_LANG_EN, "Ch:ON "),
    TRANSLATION("eye.ch_on",             S5_LANG_ZH, "通道开 "),
    TRANSLATION("eye.dial_off",          S5_LANG_EN, "AF-ON+Dial Offset"),
    TRANSLATION("eye.dial_off",          S5_LANG_ZH, "AF-ON+拨轮微调"),
    TRANSLATION("eye.focus_ch",          S5_LANG_EN, "LiDAR Focus Ch"),
    TRANSLATION("eye.focus_ch",          S5_LANG_ZH, "LiDAR对焦通道"),
    TRANSLATION("eye.idle_f",            S5_LANG_EN, "Idle F="),
    TRANSLATION("eye.idle_f",            S5_LANG_ZH, "无包 F="),
    TRANSLATION("eye.last_args",         S5_LANG_EN, "Last Focus Args"),
    TRANSLATION("eye.last_args",         S5_LANG_ZH, "最近对焦参数"),
    TRANSLATION("eye.offset",            S5_LANG_EN, "Distance Offset"),
    TRANSLATION("eye.offset",            S5_LANG_ZH, "对焦距离偏移"),
    TRANSLATION("eye.reset",             S5_LANG_EN, "Reset & Recheck"),
    TRANSLATION("eye.reset",             S5_LANG_ZH, "清零遥测并重检"),
    TRANSLATION("eye.spoof_id",          S5_LANG_EN, "Spoof DC-S5D ID"),
    TRANSLATION("eye.spoof_id",          S5_LANG_ZH, "伪装DC-S5D型号"),
    TRANSLATION("eye.spoof_pfx",         S5_LANG_EN, "Spoof "),
    TRANSLATION("eye.spoof_pfx",         S5_LANG_ZH, "伪装"),
    TRANSLATION("eye.status",            S5_LANG_EN, "Channel & Spoof"),
    TRANSLATION("eye.status",            S5_LANG_ZH, "通道与伪装状态"),
    TRANSLATION("eye.stock_s5",          S5_LANG_EN, "Stock DC-S5"),
    TRANSLATION("eye.stock_s5",          S5_LANG_ZH, "原厂DC-S5"),
    TRANSLATION("eye.telem",             S5_LANG_EN, "LiDAR Telemetry"),
    TRANSLATION("eye.telem",             S5_LANG_ZH, "雷达指令遥测"),
    TRANSLATION("eye.toast_ch_on",       S5_LANG_EN, "LidarEye focus channel ON"),
    TRANSLATION("eye.toast_ch_on",       S5_LANG_ZH, "LidarEye 对焦通道已开启"),
    TRANSLATION("eye.toast_dial_off",    S5_LANG_EN, "AF-ON+Dial offset OFF"),
    TRANSLATION("eye.toast_dial_off",    S5_LANG_ZH, "AF-ON+拨轮微调已关"),
    TRANSLATION("eye.toast_dial_on",     S5_LANG_EN, "AF-ON+Dial: Rear +-1 / Front +-10"),
    TRANSLATION("eye.toast_dial_on",     S5_LANG_ZH, "AF-ON+拨轮: 后轮+-1 / 前轮+-10"),
    TRANSLATION("eye.toast_pb5_wait",    S5_LANG_EN, "Waiting for 09_postboot5"),
    TRANSLATION("eye.toast_pb5_wait",    S5_LANG_ZH, "等待 09_postboot5 就绪"),
    TRANSLATION("eye.toast_reset_ok",    S5_LANG_EN, "Stats reset; LidarEye ready"),
    TRANSLATION("eye.toast_reset_ok",    S5_LANG_ZH, "遥测已清零，LidarEye 通道就绪"),
    TRANSLATION("eye.toast_restored_s5", S5_LANG_EN, "Restored DC-S5 (replug USB)"),
    TRANSLATION("eye.toast_restored_s5", S5_LANG_ZH, "已还原DC-S5(重插USB生效)"),
    TRANSLATION("eye.toast_spoof_on",    S5_LANG_EN, "DC-S5D spoof ON (replug USB)"),
    TRANSLATION("eye.toast_spoof_on",    S5_LANG_ZH, "DC-S5D 伪装开(重插USB生效)"),
    TRANSLATION("eye.toast_spoof_wait",  S5_LANG_EN, "Spoof pending PB5 anchors"),
    TRANSLATION("eye.toast_spoof_wait",  S5_LANG_ZH, "伪装待PB5就绪(锚点未齐)"),
    TRANSLATION("eye.toast_stock_ptp",   S5_LANG_EN, "Stock S5 PTP restored"),
    TRANSLATION("eye.toast_stock_ptp",   S5_LANG_ZH, "已恢复原厂 S5 PTP 行为"),
    TRANSLATION("eye.toast_wait_pb5",    S5_LANG_EN, "Enabled (awaiting PB5)"),
    TRANSLATION("eye.toast_wait_pb5",    S5_LANG_ZH, "已开启(等待 PB5 加载)"),
    TRANSLATION("eye.verified",          S5_LANG_EN, "HW Verified (S5+DJI)"),
    TRANSLATION("eye.verified",          S5_LANG_ZH, "实机已验 (S5+DJI)"),
    TRANSLATION("eye.wait_pb5",          S5_LANG_EN, "Wait PB5 "),
    TRANSLATION("eye.wait_pb5",          S5_LANG_ZH, "待PB5就绪 锚点"),
};

typedef int  (*lidar_ptp_fn)(uint32_t ptp_id, const uint8_t *payload, uint32_t payload_len);
typedef int  (*cam_ctl_fn)(const uint32_t *hdr, const void *data, uint32_t len);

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
static const S5SysSvc   *s_sys            = 0;
static const S5HookSvc  *s_hook           = 0;
static const S5UiSvc    *s_ui             = 0;
static const S5SchedSvc *s_sched          = 0;
static const S5KeySvc   *s_key            = 0;
static const S5KvSvc    *s_kv             = 0;
static S5KvHandle        s_kv_h           = S5_KV_INVALID_HANDLE;
static S5HookId          s_hk_lidar       = S5_HOOK_INVALID_ID;
static lidar_ptp_fn      s_next_lidar     = 0;
static S5SchedHandle     s_pb5_timer      = S5_SCHED_INVALID_HANDLE;
static S5KeyHandle       s_key_dial_h     = S5_KEY_INVALID_HANDLE;

/* User switches & signed distance offset (persisted via Luminol unified KV) */
static int32_t           s_enable_lidar   = 1; /* Unlock PTP 0x03010031 / 0x03010032 */
static int32_t           s_spoof_s5d      = 1; /* Report "DC-S5D" over USB iProduct + PTP GetDeviceInfo */
static int32_t           s_offset         = 0; /* Signed distance offset applied to 0x03010031 (-1000..+1000) */
static int32_t           s_dial_offset    = 1; /* Live View AF-ON + Rear(+-1)/Front(+-10) dial adjustment */

/* Runtime mount & spoof readback state */
static uint8_t           s_pb5_hooked     = 0u;
static uint8_t           s_anchors_ok     = 0u; /* 0..4 */
static uint8_t           s_spoof_applied  = 0u; /* 0..5 slots active */
static volatile uint8_t  s_deinited       = 0u;

/* Live LiDAR PTP telemetry (observable in Luminol UI & DevLink MEM_READ) */
static volatile uint32_t s_cmd31_hits     = 0u;
static volatile uint32_t s_cmd32_hits     = 0u;
static volatile uint32_t s_last_raw_p0    = 0u;
static volatile uint32_t s_last_p0        = 0u;
static volatile uint32_t s_last_p1        = 0u;
static volatile int32_t  s_last_cam_rc    = -1; /* -1=none yet, 0=OK, 2=INVAL, 5=NOT_MF/NOT_READY */
static volatile uint16_t s_last_cmd_id    = 0u;

static int32_t eye_clamp_offset(int32_t v) {
    if (v < EYE_OFFSET_MIN) return EYE_OFFSET_MIN;
    if (v > EYE_OFFSET_MAX) return EYE_OFFSET_MAX;
    return v;
}

static uint32_t eye_apply_distance_offset(uint32_t raw_p0, int32_t offset) {
    int32_t off = eye_clamp_offset(offset);
    if (off == 0)
        return raw_p0;
    int64_t adj = (int64_t)raw_p0 + (int64_t)off;
    if (adj < 1)
        return 1u;
    if (adj > (int64_t)0xFFFFFFFFu)
        return 0xFFFFFFFFu;
    return (uint32_t)adj;
}

static int32_t eye_calc_dial_delta(uint32_t b1_trig, int8_t front_delta, int8_t rear_delta) {
    int32_t delta = 0;

    if (b1_trig & (EYE_DIAL_REAR_L_BIT | EYE_DIAL_REAR_R_BIT)) {
        int32_t clicks = (int32_t)rear_delta;
        if (clicks < 0) clicks = -clicks;
        if (clicks < 1) clicks = 1;
        if (b1_trig & EYE_DIAL_REAR_L_BIT) delta -= clicks;
        if (b1_trig & EYE_DIAL_REAR_R_BIT) delta += clicks;
    }

    if (b1_trig & (EYE_DIAL_FRONT_L_BIT | EYE_DIAL_FRONT_R_BIT)) {
        int32_t clicks = (int32_t)front_delta;
        if (clicks < 0) clicks = -clicks;
        if (clicks < 1) clicks = 1;
        if (b1_trig & EYE_DIAL_FRONT_L_BIT) delta -= clicks * 10;
        if (b1_trig & EYE_DIAL_FRONT_R_BIT) delta += clicks * 10;
    }

    return delta;
}

static void eye_append_signed_i32(char *dst, uint32_t *pos, uint32_t cap, int32_t v) {
    if (v > 0)
        s5_str_append_ch(dst, pos, cap, '+');
    s5_str_append_i32(dst, pos, cap, v);
}

static int wr_u32_data_verified(uint32_t va, uint32_t val) {
    s5_mmio_wr32(va, val);
    s5_dmb_sy();
    if (s_sys && s_sys->dcache_clean_inv)
        s_sys->dcache_clean_inv(va, 4u);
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

    if (enable && s_sys && s_sys->dcache_clean)
        s_sys->dcache_clean((uint32_t)(uintptr_t)s_fake_model_blk, (uint32_t)sizeof(s_fake_model_blk));

    uint8_t active = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t target = enable ? eye_fake_addr_for_slot(i) : k_model_lit_slots[i].stock_val;
        if (wr_u32_data_verified(k_model_lit_slots[i].lit_addr, target) && enable)
            active++;
    }
    s_spoof_applied = enable ? active : 0u;
}

/* Chained BL replacement for 09_postboot5 @ 0x07F6163E (bl 0x07F60C68).
 * Exact stock semantics of 0x07F60C68 without the S5D EEPROM/dest gate at 0x07F60C80..0x07F60C96,
 * plus optional signed distance offset calibration on 0x03010031 (cmd 0x68). */
static int eye_hook_lidar_ptp(uint32_t ptp_id, const uint8_t *payload, uint32_t payload_len) {
    if (!s_enable_lidar || s_deinited)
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

    uint32_t raw_p0 = s5_rd_u32le(payload);
    uint32_t params[2] = { raw_p0, 0u };
    if (need_bytes == 8u) {
        params[1] = s5_rd_u32le(payload + 4u);
    } else {
        s5_dmb_sy();
        int32_t off = *(const volatile int32_t *)&s_offset;
        params[0] = eye_apply_distance_offset(raw_p0, off);
    }

    uint32_t msg_hdr[2] = { CAM_CTL_CAT_FOCUS, cmd_id };
    cam_ctl_fn dispatch = (cam_ctl_fn)(uintptr_t)(VA_CAM_CTL_DISPATCH | 1u);
    int rc = dispatch(msg_hdr, params, need_bytes);

    s_last_raw_p0 = raw_p0;
    s_last_p0     = params[0];
    s_last_p1     = params[1];
    s_last_cam_rc = (int32_t)rc;
    s5_dmb_sy();
    s_last_cmd_id = (uint16_t)cmd_id;
    return (rc == 0) ? 1 : 0;
}

/* Live View AF-ON + Rear Dial (+-1) / Front Dial (+-10) signed offset calibration via S5KeySvc.
 * Pure RAM (zero SD I/O on key-poll path) with translucent OpenVG toast feedback. */
static int eye_on_dial_key(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (!ev || s_deinited || !s_enable_lidar || !s_dial_offset || !s_pb5_hooked)
        return S5_KEY_PASS;

    int32_t delta = eye_calc_dial_delta(ev->b1_trig, ev->front_dial_delta, ev->rear_dial_delta);
    if (delta == 0)
        return S5_KEY_PASS;

    int32_t cur_off = *(const volatile int32_t *)&s_offset;
    int32_t new_off = eye_clamp_offset(cur_off + delta);
    *(volatile int32_t *)&s_offset = new_off;
    s5_dmb_sy();

    if (s_kv && s_kv_h != S5_KV_INVALID_HANDLE && s_kv->set_i32)
        (void)s_kv->set_i32(s_kv_h, "_ui.8", new_off);

    if (s_ui) {
        if (s_ui->toast) {
            char tbuf[S5_UI_TOAST_MAX];
            uint32_t pos = 0u;
            tbuf[0] = '\0';
            s5_str_append(tbuf, &pos, sizeof(tbuf), "LiDAR ");
            eye_append_signed_i32(tbuf, &pos, sizeof(tbuf), new_off);

            uint32_t hits31 = s_cmd31_hits;
            uint32_t raw_p0 = s_last_raw_p0;
            if (hits31 > 0u) {
                uint32_t sent = eye_apply_distance_offset(raw_p0, new_off);
                s5_str_append(tbuf, &pos, sizeof(tbuf), " (");
                s5_str_append_u32(tbuf, &pos, sizeof(tbuf), raw_p0);
                s5_str_append_ch(tbuf, &pos, sizeof(tbuf), '>');
                s5_str_append_u32(tbuf, &pos, sizeof(tbuf), sent);
                s5_str_append_ch(tbuf, &pos, sizeof(tbuf), ')');
            } else {
                s5_str_append(tbuf, &pos, sizeof(tbuf), " (idle)");
            }
            s_ui->toast(tbuf, 1600u);
        }
    }

    return S5_KEY_CONSUME;
}

static void eye_sync_dial_key_active(void) {
    if (s_key && s_key->set_active && s_key_dial_h != S5_KEY_INVALID_HANDLE) {
        int active = (!s_deinited && s_enable_lidar && s_dial_offset) ? 1 : 0;
        (void)s_key->set_active(s_key_dial_h, active);
    }
}

static void eye_ensure_pb5_ready(void) {
    if (!s_hook || s_deinited) return;
    if (eye_verify_pb5_anchors() != 4u) return;

    /* Install BL hook at 0x07F6163E once stock instruction is resident in RAM
     * (aligned halfword reads: 0x07F6163E is 4n+2 aligned!) */
    const volatile uint16_t *pc = (const volatile uint16_t *)(uintptr_t)VA_PB5_LIDAR_CALLSITE;
    uint32_t insn = (uint32_t)pc[0] | ((uint32_t)pc[1] << 16);
    if (!s_pb5_hooked && insn != PB5_LIDAR_CALLSITE_STOCK &&
        s_hook->struct_size >= (uint32_t)(offsetof(S5HookSvc, heal_stale_bl) + sizeof(s_hook->heal_stale_bl)) &&
        s_hook->heal_stale_bl) {
        if (s_hook->heal_stale_bl(VA_PB5_LIDAR_CALLSITE, PB5_LIDAR_CALLSITE_STOCK) > 0)
            insn = PB5_LIDAR_CALLSITE_STOCK;
    }
    if (!s_pb5_hooked && insn == PB5_LIDAR_CALLSITE_STOCK) {
        if (s_hook->hook_bl(VA_PB5_LIDAR_CALLSITE, (void *)eye_hook_lidar_ptp,
                            &s_hk_lidar, (void **)&s_next_lidar) == S5_HOOK_OK) {
            s_pb5_hooked = 1u;
            S5_SYS_LOG(s_sys, "[lidareye] 09_postboot5 LiDAR PTP hook active @ 0x07F6163E\n");
        }
    }

    /* Synchronize 5 USB/PTP model literal-pool pointers with current toggle */
    eye_apply_model_spoof(s_spoof_s5d ? 1 : 0);
}

/* ============================================================================
 * Lifecycle Teardown (DevLink Hot-Unload deinit + Warm-Reboot dram_sleep)
 * ============================================================================ */

static void eye_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    if (!s_deinited && (!s_pb5_hooked || (s_spoof_s5d && s_spoof_applied != 5u)))
        eye_ensure_pb5_ready();
}

static void eye_restore_all_ex(s5_deinit_reason_t reason) {
    s_deinited = 1u;
    s5_dsb_sy();
    if (s_key && s_key->unregister_hook && s_key_dial_h != S5_KEY_INVALID_HANDLE) {
        (void)s_key->unregister_hook(s_key_dial_h);
    }
    s_key_dial_h = S5_KEY_INVALID_HANDLE;
    eye_apply_model_spoof(0);
    /* Core already removes timers & plugin hooks before S5_DEINIT_UNLOAD and calls
     * s5_hook_remove_all_poweroff() after S5_DEINIT_POWER_OFF; never double-remove stale IDs! */
    s_pb5_timer  = S5_SCHED_INVALID_HANDLE;
    s_hk_lidar   = S5_HOOK_INVALID_ID;
    s_next_lidar = 0;
    s_pb5_hooked = 0u;
    if (reason == S5_DEINIT_UNLOAD && s_sys && s_sys->yield_ms)
        s_sys->yield_ms(40u);
}

/* ============================================================================
 * Luminol Declarative UI Callbacks ("LidarEye")
 * ============================================================================ */

static int32_t eye_get_i32(void *ctx) {
    return *(const volatile int32_t *)ctx;
}

static void eye_set_lidar(void *ctx, int32_t v) {
    *(volatile int32_t *)ctx = v ? 1 : 0;
    s5_dmb_sy();
    eye_sync_dial_key_active();
    eye_ensure_pb5_ready();
    if (s_ui && s_ui->is_open && s_ui->is_open()) {
        s_ui->invalidate();
        if (!v)
            s_ui->toast("eye.toast_stock_ptp", 1500u);
        else if (s_pb5_hooked)
            s_ui->toast("eye.toast_ch_on", 1500u);
        else
            s_ui->toast("eye.toast_wait_pb5", 1600u);
    }
}

static void eye_set_spoof(void *ctx, int32_t v) {
    *(volatile int32_t *)ctx = v ? 1 : 0;
    s5_dmb_sy();
    eye_ensure_pb5_ready();
    if (s_ui && s_ui->is_open && s_ui->is_open()) {
        s_ui->invalidate();
        if (!v)
            s_ui->toast("eye.toast_restored_s5", 1600u);
        else if (s_spoof_applied == 5u)
            s_ui->toast("eye.toast_spoof_on", 1600u);
        else
            s_ui->toast("eye.toast_spoof_wait", 1700u);
    }
}

static void eye_set_offset(void *ctx, int32_t v) {
    *(volatile int32_t *)ctx = eye_clamp_offset(v);
    s5_dmb_sy();
    if (s_ui && s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

static void eye_set_dial_offset(void *ctx, int32_t v) {
    *(volatile int32_t *)ctx = v ? 1 : 0;
    s5_dmb_sy();
    eye_sync_dial_key_active();
    if (s_ui && s_ui->is_open && s_ui->is_open()) {
        s_ui->invalidate();
        s_ui->toast(v ? "eye.toast_dial_on" : "eye.toast_dial_off", 1600u);
    }
}

static void eye_fmt_offset(void *ctx, char *buf, uint32_t cap) {
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    int32_t v = eye_clamp_offset(*(const volatile int32_t *)ctx);
    eye_append_signed_i32(buf, &pos, cap, v);
}

static void eye_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    /* Strictly read-only inside OpenVG UI render callback (PB5 attach runs on eye_timer_cb) */
    if (!s_pb5_hooked) {
        s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, "eye.wait_pb5"));
        s5_str_append_u32(buf, &pos, cap, s_anchors_ok);
        s5_str_append(buf, &pos, cap, "/4");
        return;
    }

    s5_str_append(buf, &pos, cap,
                  s_enable_lidar ? S5_UI_TR(s_ui, "eye.ch_on") : S5_UI_TR(s_ui, "eye.ch_off"));
    if (s_spoof_s5d && s_spoof_applied == 5u) {
        s5_str_append(buf, &pos, cap, "S5D(5/5)");
    } else if (s_spoof_s5d) {
        s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, "eye.spoof_pfx"));
        s5_str_append_u32(buf, &pos, cap, s_spoof_applied);
        s5_str_append(buf, &pos, cap, "/5");
    } else {
        s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, "eye.stock_s5"));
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
    int32_t rc = s_last_cam_rc;
    if (rc < 0) {
        s5_str_append(buf, &pos, cap, "-");
    } else {
        s5_str_append_u32(buf, &pos, cap, (uint32_t)rc);
    }
}

static void eye_fmt_last_params(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    uint16_t cmd_id = s_last_cmd_id;
    s5_dmb_sy();
    if (cmd_id == 0u) {
        uint16_t flg  = s5_mmio_rd16(VA_EEP_OW_S5D_FLAG);
        uint16_t dest = s5_mmio_rd16(VA_EEP_OW_DEST_CODE);
        s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, "eye.idle_f"));
        s5_str_append_u32(buf, &pos, cap, flg);
        s5_str_append(buf, &pos, cap, " D=0x");
        s5_str_append_hex16(buf, &pos, cap, dest);
        return;
    }

    uint32_t raw_p0 = s_last_raw_p0;
    uint32_t p0     = s_last_p0;
    uint32_t p1     = s_last_p1;
    if (cmd_id == CAM_CTL_CMD_LIDAR_1) {
        s5_str_append_u32(buf, &pos, cap, raw_p0);
        if (p0 != raw_p0) {
            s5_str_append_ch(buf, &pos, cap, '>');
            s5_str_append_u32(buf, &pos, cap, p0);
        } else {
            s5_str_append(buf, &pos, cap, " (0x");
            s5_str_append_hex32(buf, &pos, cap, p0);
            s5_str_append_ch(buf, &pos, cap, ')');
        }
        return;
    }

    s5_str_append(buf, &pos, cap, "0x");
    s5_str_append_hex32(buf, &pos, cap, p0);
    if (cmd_id == CAM_CTL_CMD_LIDAR_2) {
        s5_str_append(buf, &pos, cap, " / ");
        s5_str_append_hex32(buf, &pos, cap, p1);
    }
}

static void eye_fmt_version(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, "eye.verified"));
}

static void eye_act_reset_recheck(void *ctx) {
    (void)ctx;
    s_cmd31_hits  = 0u;
    s_cmd32_hits  = 0u;
    s_last_raw_p0 = 0u;
    s_last_p0     = 0u;
    s_last_p1     = 0u;
    s_last_cam_rc = -1;
    s_last_cmd_id = 0u;
    s5_dmb_sy();
    eye_ensure_pb5_ready();
    if (s_ui) {
        s_ui->invalidate();
        if (s_pb5_hooked)
            s_ui->toast("eye.toast_reset_ok", 1500u);
        else
            s_ui->toast("eye.toast_pb5_wait", 1500u);
    }
}

static int eye_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_key   = (const S5KeySvc   *)ctx->query_service(S5_SVC_KEY,   1u);
    const S5KvSvc *kv_svc = (const S5KvSvc *)ctx->query_service(S5_SVC_KV, 1u);
    if (!s_sys || !s_hook || !s_ui ||
        s_ui->struct_size < (uint32_t)(offsetof(S5UiSvc, close) + sizeof(s_ui->close)))
        return -1;
    s_deinited      = 0u;
    s_enable_lidar  = 1;
    s_spoof_s5d     = 1;
    s_offset        = 0;
    s_dial_offset   = 1;
    s_pb5_hooked    = 0u;
    s_spoof_applied = 0u;
    s_last_cam_rc   = -1;
    s_last_raw_p0   = 0u;
    s_last_p0       = 0u;
    s_last_p1       = 0u;
    s_last_cmd_id   = 0u;
    s_pb5_timer     = S5_SCHED_INVALID_HANDLE;
    s_key_dial_h    = S5_KEY_INVALID_HANDLE;

    (void)S5_UI_REG_TR(s_ui, k_eye_tr);

    /* Pre-load persisted values BEFORE touching 09_postboot5 literals so
     * a user who disabled DC-S5D spoofing never gets transient spoof on boot. */
    s_kv = kv_svc;
    s_kv_h = S5_KV_INVALID_HANDLE;
    if (kv_svc && kv_svc->open_self && kv_svc->get_i32) {
        s_kv_h = kv_svc->open_self();
        if (s_kv_h != S5_KV_INVALID_HANDLE) {
            int32_t v = 0;
            if (kv_svc->get_i32(s_kv_h, "_ui.1", &v) == S5_KV_OK)
                s_enable_lidar = v ? 1 : 0;
            if (kv_svc->get_i32(s_kv_h, "_ui.2", &v) == S5_KV_OK)
                s_spoof_s5d = v ? 1 : 0;
            if (kv_svc->get_i32(s_kv_h, "_ui.8", &v) == S5_KV_OK)
                s_offset = eye_clamp_offset(v);
            if (kv_svc->get_i32(s_kv_h, "_ui.9", &v) == S5_KV_OK)
                s_dial_offset = v ? 1 : 0;
        }
    }

    /* 1. Register Luminol L1 tab ("LidarEye") FIRST so UI failure never leaks hooks/timers! */
    S5UiHandle l1 = s_ui->add_l1_tab("LidarEye", FOURCC_LEYE);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[9] = {
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "eye.focus_ch",
            .ctx = &s_enable_lidar, .get_val = eye_get_i32, .set_val = eye_set_lidar,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 2u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "eye.spoof_id",
            .ctx = &s_spoof_s5d, .get_val = eye_get_i32, .set_val = eye_set_spoof,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 8u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "eye.offset",
            .int_min = EYE_OFFSET_MIN, .int_max = EYE_OFFSET_MAX,
            .int_step = 1, .int_fast_step = 10,
            .ctx = &s_offset, .get_val = eye_get_i32, .set_val = eye_set_offset,
            .format_val = eye_fmt_offset,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 9u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "eye.dial_off",
            .ctx = &s_dial_offset, .get_val = eye_get_i32, .set_val = eye_set_dial_offset,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "eye.status",
            .format_val = eye_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 4u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "eye.telem",
            .format_val = eye_fmt_telemetry,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "eye.last_args",
            .format_val = eye_fmt_last_params,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 6u, .kind = S5_UI_ACTION,
            .label = "eye.reset",
            .on_action = eye_act_reset_recheck,
        },
        {
            .plugin_fourcc = FOURCC_LEYE, .item_id = 7u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_DISABLED,
            .label = "eye.build",
            .format_val = eye_fmt_version,
        },
    };

    for (uint32_t i = 0u; i < 9u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -11;
    }

    /* 2. Register optional Live View AF-ON + Rear/Front Dial offset calibration hook */
    if (s_key && s_key->register_hook &&
        s_key->struct_size >= (uint32_t)(offsetof(S5KeySvc, set_active) + sizeof(s_key->set_active))) {
        S5KeyHookSpec ks;
        s5_memset(&ks, 0, sizeof(ks));
        ks.plugin_fourcc = FOURCC_LEYE;
        ks.key_id        = S5_KEY_ID_ANY;
        ks.scope_mask    = S5_KEY_SCOPE_LIVEVIEW;
        ks.ev_mask       = S5_KEY_EV_PRESS;
        ks.priority      = 10;
        ks.b1_mask       = EYE_DIAL_B1_MASK;
        ks.hold_key_id   = S5_KEY_ID_AF_ON;
        ks.on_key        = eye_on_dial_key;
        s_key_dial_h     = s_key->register_hook(&ks);
        eye_sync_dial_key_active();
    }

    /* 3. Attach 09_postboot5 LiDAR PTP hook & optional DC-S5D model literal spoof
     *    (power-off teardown handled cleanly via Core ABI v3 on_deinit(S5_DEINIT_POWER_OFF)) */
    eye_ensure_pb5_ready();

    /* 3B. Lazy s5_sched timer in case 09_postboot5 arrives after on_register() */
    if (s_sched && s_sched->add_timer)
        s_pb5_timer = s_sched->add_timer(500u, eye_timer_cb, 0);

    s_sys->trace_push('E');
    S5_SYS_LOG(s_sys, "[lidareye] LidarEye ready (HW-verified S5+DJI 0x03010031/32 + offset + AF-ON dial)\n");
    return 0;
}

static void eye_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    eye_restore_all_ex(reason);
}

static const S5PluginDesc g_eye_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "lidareye",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = eye_on_register,
    .on_config_ready = 0,
    .on_deinit       = eye_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_eye_desc;
}
