/* 混合变焦与无级裁切变焦插件 (Hybrid Zoom / Crop Zoom): hzoom.s5p (严格 FAT32 8.3 · ABI v3 S5P3)
 *
 * 版本：v2.7 — 新增 >4K 满宽视频（6K OG / 5.9K / 5.4K / HDMI RAW）自动防死锁门控与拍照档红点起录前置哨兵：
 *   1. 1:1 取景/成片对齐 (8 处纯 32-bit Thumb-2 BL Hook，0 Inline Hook，首次启动 OFF = 0/8 驻留)：
 *      - 0x065C14B8 (BL 0x065C8DB4): LiveView / 视频倍率 ([r4+#0x20C] & Q16 [r4+#0x114])
 *      - 0x0653D744 (BL 0x065C8DB4): 0x0653D6E0 第二裁切框（过滤静态拍照调用方 0x067991D0/0x067992B2，消除 r²）
 *      - 0x06530488 (BL 0x065C8DB4): 照片共用倍率 ([r4+#0x620])
 *      - 0x06525B0A (BL 0x065C8DB4): AF / 测光 ExZoom 坐标缩放
 *      - 0x067425A6 (BL 0x067422B2): JPEG 描述符构建 (单拍纯 JPEG 路径，三对宽高 48x32 同步)
 *      - 0x06743044 (BL 0x067422B2): JPEG 描述符构建 (RAW+JPEG 孪生路径，三对宽高 48x32 同步)
 *      - 0x07804CB6 (BL 0x078047EE): 07_postboot3 EXIF 标签头识别（前置校验 S5_PB3_LOAD_MAGIC + 原厂指纹 + 自愈重试）
 *      - 0x07804CE4 (BL 0x078045E2): 07_postboot3 EXIF 0xA405 (35mm 等效焦距) 写入（保留 0x920A 物理焦距）
 *   2. 开关机状态持久化 & 视频混合变焦实时联动 & 角标避让 (#144)：
 *      - 工作模式接入 S5_UI_FLAG_PERSIST，KV 回放延迟至 on_config_ready() 统一校验指纹并挂载 Hook；
 *      - 录像锁倍默认 OFF 且仅作用于手动 Crop 模式，Hybrid 模式录像中始终随镜头变焦环实时缩放；
 *      - 取景角标落位于右上角第二行（紧贴 dualiso 58..88 角标下方 8px 间距，含 WFM 三者同开避让）。
 *   3. 双通道一键秒回 1.00x（零冲突）：
 *      - 通道 A：长按快捷键 500ms（默认 Fn2）直接归 1.00x 并退出调倍态；
 *      - 通道 B：进入调倍态后点按 MENU/SET 中键瞬间归 1.00x（非调倍态 100% 透传原厂菜单）。
 *   4. ABI v3 & 安全门禁加固：
 *      - 9 点 03_program 原厂指令指纹 + 6 点 07_postboot3 魔数/指纹校验，任一失配整项拒绝零修改；
 *      - 纯字节安全读写（严守 -mno-unaligned-access）；s_boot_ready 隔离启动 KV 回放与用户交互；
 *      - on_deinit 明确区分 S5_DEINIT_UNLOAD（完整排空还原）与 S5_DEINIT_POWER_OFF（纯 RAM 极速零睡眠还原）；
 *      - 960x640 可见视口钳位 + 双语 i18n 键表 (k_hz_tr) + 零外部符号 + 纯整数逻辑（默认 SoftFP-ABI 兼容）。
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"
#include "hzoom_inc/s5_hzoom_logic.h"

#define FOURCC_HZOM                 0x4D4F5A48u /* "HZOM" */

/* ========================= 双语国际化键表 (ZH / EN · 前缀 "hz." · 严格升序供 O(log N) 二分查找) ========================= */
static const S5TrEntry k_hz_tr[] = {
    TRANSLATION("hz.act_toggle",       S5_LANG_EN, "Zoom Dial Toggle"),
    TRANSLATION("hz.act_toggle",       S5_LANG_ZH, "变焦调倍切换"),
    TRANSLATION("hz.crop_ratio",       S5_LANG_EN, "Ratio Only (Full)"),
    TRANSLATION("hz.crop_ratio",       S5_LANG_ZH, "仅倍率 (原尺寸)"),
    TRANSLATION("hz.crop_true",        S5_LANG_EN, "True Crop (48x32)"),
    TRANSLATION("hz.crop_true",        S5_LANG_ZH, "原生裁切 (48x32)"),
    TRANSLATION("hz.hud_dial_crop",    S5_LANG_EN, " [DIAL|SET=1x]"),
    TRANSLATION("hz.hud_dial_crop",    S5_LANG_ZH, " [调倍|SET回1x]"),
    TRANSLATION("hz.hud_dial_hyb_end", S5_LANG_EN, "|SET=1x]"),
    TRANSLATION("hz.hud_dial_hyb_end", S5_LANG_ZH, "|SET回1x]"),
    TRANSLATION("hz.item_crop",        S5_LANG_EN, "JPEG Crop Output"),
    TRANSLATION("hz.item_crop",        S5_LANG_ZH, "JPEG裁切输出"),
    TRANSLATION("hz.item_hotkey",      S5_LANG_EN, "Dial Toggle Key"),
    TRANSLATION("hz.item_hotkey",      S5_LANG_ZH, "调倍切换快捷键"),
    TRANSLATION("hz.item_hud",         S5_LANG_EN, "LiveView Badge"),
    TRANSLATION("hz.item_hud",         S5_LANG_ZH, "取景角标"),
    TRANSLATION("hz.item_mode",        S5_LANG_EN, "Zoom Mode"),
    TRANSLATION("hz.item_mode",        S5_LANG_ZH, "工作模式"),
    TRANSLATION("hz.item_ratio",       S5_LANG_EN, "Ratio (SET/Dial)"),
    TRANSLATION("hz.item_ratio",       S5_LANG_ZH, "倍率(中键/拨轮)"),
    TRANSLATION("hz.item_reclock",     S5_LANG_EN, "Rec Lock (Crop)"),
    TRANSLATION("hz.item_reclock",     S5_LANG_ZH, "录像锁倍(裁切)"),
    TRANSLATION("hz.item_telem",       S5_LANG_EN, "Lens Telemetry"),
    TRANSLATION("hz.item_telem",       S5_LANG_ZH, "镜头遥测(焦距/倍率)"),
    TRANSLATION("hz.key_custom",       S5_LANG_EN, "Custom Key"),
    TRANSLATION("hz.key_custom",       S5_LANG_ZH, "自定义键"),
    TRANSLATION("hz.key_disp",         S5_LANG_EN, "DISP"),
    TRANSLATION("hz.key_disp",         S5_LANG_ZH, "DISP键"),
    TRANSLATION("hz.key_fn1",          S5_LANG_EN, "Fn1 (Delete)"),
    TRANSLATION("hz.key_fn1",          S5_LANG_ZH, "Fn1(删除键)"),
    TRANSLATION("hz.key_fn2",          S5_LANG_EN, "Fn2 (Front)"),
    TRANSLATION("hz.key_fn2",          S5_LANG_ZH, "Fn2(前键)"),
    TRANSLATION("hz.key_lens",         S5_LANG_EN, "Lens Fn"),
    TRANSLATION("hz.key_lens",         S5_LANG_ZH, "镜头Fn键"),
    TRANSLATION("hz.key_off",          S5_LANG_EN, "Off"),
    TRANSLATION("hz.key_off",          S5_LANG_ZH, "关闭"),
    TRANSLATION("hz.mode_crop",        S5_LANG_EN, "Crop Zoom"),
    TRANSLATION("hz.mode_crop",        S5_LANG_ZH, "裁切变焦 (Crop)"),
    TRANSLATION("hz.mode_hybrid",      S5_LANG_EN, "Hybrid Zoom"),
    TRANSLATION("hz.mode_hybrid",      S5_LANG_ZH, "混合变焦 (Hybrid)"),
    TRANSLATION("hz.mode_off",         S5_LANG_EN, "Off (Stock)"),
    TRANSLATION("hz.mode_off",         S5_LANG_ZH, "关闭 (原厂)"),
    TRANSLATION("hz.tab",              S5_LANG_EN, "Hybrid Zoom"),
    TRANSLATION("hz.tab",              S5_LANG_ZH, "混合变焦"),
};

/* ========================= 反汇编 + 实机核验的 MC801 V2.90 固件地址与指纹 ========================= */
#define VA_FN_EXTELE_BOX2           0x0653D6E0u /* push {r4,r5,r6,lr}; mov r5, r1 */
#define VA_FN_CALC_RATIO            0x065C8DB4u /* push {r4,r5,r6,lr}; mov r4, r0 */
#define VA_FN_JPEG_DESC             0x067422B2u /* push.w {r2-r8, lr} */

#define VA_BL_EXTELE_LV_RATIO       0x065C14B8u /* BL 0x065C8DB4 */
#define VA_BL_EXTELE_STILL_BOX2     0x0653D744u /* BL 0x065C8DB4 */
#define VA_BL_EXTELE_STILL_SHARED   0x06530488u /* BL 0x065C8DB4 */
#define VA_BL_EXTELE_AF_SCALE       0x06525B0Au /* BL 0x065C8DB4 */
#define VA_BL_JPEG_DESC_SINGLE      0x067425A6u /* BL 0x067422B2 */
#define VA_BL_JPEG_DESC_ALT         0x06743044u /* BL 0x067422B2 */

/* 07_postboot3.bin EXIF 0xA405 (FocalLengthIn35mmFilm) 序列化函数与 BL 位点 */
#define VA_FN_EXIF_WRITER           0x07804C96u /* push.w {r3-r9, lr} */
#define VA_FN_EXIF_HDR              0x078047EEu /* push {r4,r5,r6,lr}; mov r6, r2 */
#define VA_FN_EXIF_VAL              0x078045E2u /* push.w {r4-r10, lr} */
#define VA_BL_EXIF_35MM_HDR         0x07804CB6u /* BL 0x078047EE(dst, tag_entry, endian) */
#define VA_BL_EXIF_35MM_VAL         0x07804CE4u /* BL 0x078045E2(dst, src, type, count, endian) */
#define EXIF_TAG_FOCAL_35MM         0xA405u

/* 原厂 Thumb-2 指令半字指纹（16-bit 对齐安全校验，严守 -mno-unaligned-access） */
#define FP_BOX2_HW1                 0xB570u
#define FP_BOX2_HW2                 0x460Du
#define FP_CALC_HW1                 0xB570u
#define FP_CALC_HW2                 0x4604u
#define FP_JPEG_HW1                 0xE92Du
#define FP_JPEG_HW2                 0x41FCu

#define FP_PB3_WRITER_HW1           0xE92Du
#define FP_PB3_WRITER_HW2           0x43F8u
#define FP_PB3_HDR_FN_HW1           0xB570u
#define FP_PB3_HDR_FN_HW2           0x4616u
#define FP_PB3_VAL_FN_HW1           0xE92Du
#define FP_PB3_VAL_FN_HW2           0x47F0u
#define FP_PB3_BL_HDR_HW1           0xF7FFu
#define FP_PB3_BL_HDR_HW2           0xFD9Au
#define FP_PB3_BL_VAL_HW1           0xF7FFu
#define FP_PB3_BL_VAL_HW2           0xFC7Du

/* 实时镜头与机身状态 DRAM 地址 (0x06512B92 / 0x0665EEA0 反汇编 + 实机核验) */
#define VA_MASTER_LENS_BASE         0x090C5D30u
#define VA_LENS_FOCAL_ALT_PTR       (VA_MASTER_LENS_BASE + 0x4E4u) /* 备选实时焦距对象指针 (+0x06, 0.1mm) */
#define VA_LENS_FOCAL_X10_U16       (VA_MASTER_LENS_BASE + 0x4EEu) /* 特殊分支焦距 (0.1 mm) */
#define VA_LENS_FOCAL_MAX_U16       (VA_MASTER_LENS_BASE + 0xA80u) /* 镜头长焦端 (mm，实机验证 105) */
#define VA_LENS_FOCAL_MIN_U16       (VA_MASTER_LENS_BASE + 0xA82u) /* 镜头广角端 (mm，实机验证 24) */
#define VA_LENS_LIVE_OBJ_BASE       0x08E21ED8u                    /* 0x0665EEA8 r8: +0x04->+0x0E (0.1mm), +0x50->+0x10 (mm) */
#define VA_OSD_MOVIE_REC_U8         0x0B3939D8u                    /* 1 = 正在录像 */
#define VA_OSD_VIDEO_MODE_U8        0x0B397588u                    /* bit 2 (0x04) = 创意视频 / S&Q / 视频 C1-C3 */
#define VA_VIDEO_CUR_QID_U16        0x08CC2038u                    /* 当前生效视频规格 QID (cinhud.c) */
#define VA_VIDEO_MOV_QID_U16        0x08CC5534u                    /* 主 MOV 规格 QID 备选 (cinhud.c) */
#define VA_HDMI_RAW_EN_U8           0x08CC59E6u                    /* 1 = HDMI RAW 输出启用 (v_patch.c) */
#define HZ_OVER4K_REC_GUARD_MS      3000u                          /* 拍照档按红点起录 >4K 视频前置 1.00x 安全窗 */

/* 硬件波形图/矢量示波器活跃矩形状态（HUD 避让，与 dualiso.c 对齐） */
#define VA_WFM_ACTIVE_TYPE_U32      0x08A9D564u
#define VA_WFM_RECT_X_U32           0x08A9D568u
#define VA_WFM_RECT_Y_U32           0x08A9D56Cu
#define VA_WFM_RECT_W_U32           0x08A9D570u
#define VA_WFM_RECT_H_U32           0x08A9D574u

/* 快捷键预设 (默认 Fn2 前键，天然避开 lut17 默认的 [•] 对焦点键) */
enum {
    HZ_KEY_FN2     = 0, /* 前置 Fn2 键 (S5_KEY_ID_FN2) */
    HZ_KEY_FN1_DEL = 1, /* 机背 Fn1/删除返回键 (S5_KEY_ID_DELETE) */
    HZ_KEY_LENS_FN = 2, /* 镜头侧 Fn 键 (S5_KEY_ID_LENS_FN) */
    HZ_KEY_DISP    = 3, /* DISP 键 (S5_KEY_ID_DISP) */
    HZ_KEY_OFF     = 4, /* 关闭快捷键 */
    HZ_KEY_COUNT   = 5,
};

#define HZ_EXTELE_BL_COUNT          4u
#define HZ_JPEG_BL_COUNT            2u
#define HZ_PB3_RETRY_MS             200u

/* HUD 配色 (对齐 Luminol 视觉规范) */
#define RGBA_PILL_BG                0x060A0E90u
#define RGBA_PILL_BG_ARMED          0x2A1A02D8u
#define RGBA_PILL_BD                0xA6B8CC66u
#define RGBA_AMBER                  0xF0AD14FFu
#define RGBA_CYAN                   0x33E6F2FFu

/* 原厂函数签名 (严格对照 03_program.bin & 07_postboot3.bin 反汇编调用约定) */
typedef uint32_t (*fn_calc_ratio_t)(const void *arg);
typedef void (*fn_jpeg_desc_t)(uint32_t size_code, uint32_t arg1,
                               uint32_t ratio_q10, uint32_t arg3,
                               void *out_desc);
typedef uint32_t (*fn_exif_hdr_t)(void *dst, const void *tag_entry, uint32_t endian);
typedef uint32_t (*fn_exif_val_t)(void *dst, const void *src, uint32_t type,
                                  uint32_t count, uint32_t endian);

typedef struct {
    uint32_t va;
    uint16_t hw1;
    uint16_t hw2;
} HzBlSite;

/* ========================= 紧凑静态状态 (.bss < 256 B，零垫片 ABI v3) ========================= */
static const S5SysSvc   *s_sys              = 0;
static const S5HookSvc  *s_hook             = 0;
static const S5UiSvc    *s_ui               = 0;
static const S5KeySvc   *s_key              = 0;
static const S5SchedSvc *s_sched            = 0;

static volatile uint8_t  s_deinited         = 0u;
static volatile uint8_t  s_boot_ready       = 0u;
static volatile uint8_t  s_hooks_quiesce    = 0u;
static uint8_t           s_hooks_installed  = 0u;
static uint8_t           s_pb3_installed    = 0u;
static volatile uint8_t  s_dial_armed       = 0u; /* 1 = 已按下快捷键进入单手拨轮调倍态 */
static volatile uint8_t  s_over4k_rec_guard = 0u; /* 1 = 拍照档刚按红点起录 >4K 视频，抢先放行 1.00x */
static volatile uint32_t s_over4k_guard_ms  = 0u; /* 前置安全窗起始时间戳 (ms) */

/* 配置项（工作模式经 S5_UI_FLAG_PERSIST 持久化；录像锁倍默认 OFF 且仅锁定手动 Crop 模式） */
static volatile int32_t  s_mode             = HZ_MODE_OFF;
static volatile int32_t  s_target_pct       = 150;
static volatile int32_t  s_hotkey_preset    = HZ_KEY_FN2;
static volatile int32_t  s_crop_style       = HZ_CROP_TRUE_PIXEL;
static volatile int32_t  s_rec_lock         = 0;
static volatile int32_t  s_hud_enable       = 1;

/* 运行时计算态与实机遥测 (volatile 保障跨任务可见性) */
static volatile uint32_t s_active_q10       = HZ_Q10_ONE;
static volatile uint32_t s_last_cap_q10     = HZ_Q10_ONE; /* 快门瞬间锁存倍率，供 EXIF 0xA405 使用 */
static volatile uint16_t s_last_cap_fx10    = 0u;         /* 快门瞬间锁存物理焦距 (0.1mm) */
static volatile uint8_t  s_exif_a405_armed  = 0u;         /* 1 = 当前 EXIF 序列化正在写 0xA405 */
static volatile uint32_t s_exif_a405_dst    = 0u;         /* 0x07804CB6 传入的序列化缓冲指针（同帧防误匹配） */
static volatile uint16_t s_last_focal_x10   = 0u;
static volatile uint16_t s_last_fmin        = 0u;
static volatile uint16_t s_last_fmax        = 0u;
static volatile uint32_t s_lv_hits          = 0u;
static volatile uint32_t s_jpeg_hits        = 0u;
static volatile uint16_t s_last_jpeg_w      = 0u;
static volatile uint16_t s_last_jpeg_h      = 0u;

/* 持久化 Hook 句柄与 next_fn 槽位 (严格 static 全局变量，严禁放栈上) */
static S5HookId          s_hook_ex_ids[HZ_EXTELE_BL_COUNT];
static void             *s_next_ex_fn[HZ_EXTELE_BL_COUNT];
static S5HookId          s_hook_jpeg_ids[HZ_JPEG_BL_COUNT];
static void             *s_next_jpeg_fn[HZ_JPEG_BL_COUNT];
static S5HookId          s_hook_exif_hdr_id = S5_HOOK_INVALID_ID;
static S5HookId          s_hook_exif_val_id = S5_HOOK_INVALID_ID;
static void             *s_next_exif_hdr    = 0;
static void             *s_next_exif_val    = 0;

static S5UiHandle        s_hud_handle       = S5_UI_INVALID_HANDLE;
static S5KeyHandle       s_act_toggle_h     = S5_KEY_INVALID_HANDLE;
static S5KeyHandle       s_key_toggle_fb_h  = S5_KEY_INVALID_HANDLE;
static S5KeyHandle       s_key_dial_l       = S5_KEY_INVALID_HANDLE;
static S5KeyHandle       s_key_dial_r       = S5_KEY_INVALID_HANDLE;
static S5KeyHandle       s_key_reset_center = S5_KEY_INVALID_HANDLE;
static S5KeyHandle       s_key_movie_guard  = S5_KEY_INVALID_HANDLE;
static S5SchedHandle     s_pb3_timer_h      = S5_SCHED_INVALID_HANDLE;

static const HzBlSite HZ_EXTELE_BL_SITES[HZ_EXTELE_BL_COUNT] = {
    { VA_BL_EXTELE_LV_RATIO,     0xF007u, 0xFC7Cu },
    { VA_BL_EXTELE_STILL_BOX2,   0xF08Bu, 0xFB36u },
    { VA_BL_EXTELE_STILL_SHARED, 0xF098u, 0xFC94u },
    { VA_BL_EXTELE_AF_SCALE,     0xF0A3u, 0xF953u },
};

static const HzBlSite HZ_JPEG_BL_SITES[HZ_JPEG_BL_COUNT] = {
    { VA_BL_JPEG_DESC_SINGLE,    0xF7FFu, 0xFE84u },
    { VA_BL_JPEG_DESC_ALT,       0xF7FFu, 0xF935u },
};

static const char *const HZ_MODE_LABELS[HZ_MODE_COUNT] = {
    "hz.mode_off", "hz.mode_hybrid", "hz.mode_crop",
};

static const char *const HZ_CROP_LABELS[HZ_CROP_STYLE_COUNT] = {
    "hz.crop_true", "hz.crop_ratio",
};

static const char *const HZ_KEY_LABELS[HZ_KEY_COUNT] = {
    "hz.key_fn2", "hz.key_fn1", "hz.key_lens", "hz.key_disp", "hz.key_off",
};

/* ========================= 对齐安全内存读写（严守 -mno-unaligned-access） ========================= */

static inline uint8_t hz_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static inline uint16_t hz_rd16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static inline uint32_t hz_rd32(uint32_t va) {
    return *(const volatile uint32_t *)(uintptr_t)va;
}

/* 任意字节对齐安全读取/写入 16-bit LE（避免外部指针奇数对齐触发 ARMv7 Alignment Fault） */
static inline uint16_t hz_rd16_unaligned(const void *ptr) {
    const volatile uint8_t *b = (const volatile uint8_t *)ptr;
    return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static inline void hz_wr16_unaligned(void *ptr, uint16_t v) {
    volatile uint8_t *b = (volatile uint8_t *)ptr;
    b[0] = (uint8_t)(v & 0xFFu);
    b[1] = (uint8_t)(v >> 8);
}

static inline int hz_match_hw2(uint32_t va, uint16_t hw1, uint16_t hw2) {
    return (hz_rd16(va) == hw1 && hz_rd16(va + 2u) == hw2) ? 1 : 0;
}

static inline int hz_is_thumb_bl_or_stock(uint32_t va, uint16_t exp_hw1, uint16_t exp_hw2) {
    uint16_t hw1 = hz_rd16(va);
    uint16_t hw2 = hz_rd16(va + 2u);
    if (hw1 == exp_hw1 && hw2 == exp_hw2) return 1;
    /* 允许前序插件链式挂接后的合法 Thumb-2 32-bit BL */
    return ((hw1 & 0xF800u) == 0xF000u && (hw2 & 0xD000u) == 0xD000u) ? 1 : 0;
}

static uint32_t hz_preset_to_key_id(int32_t preset) {
    if (preset == HZ_KEY_FN2)     return S5_KEY_ID_FN2;
    if (preset == HZ_KEY_FN1_DEL) return S5_KEY_ID_DELETE;
    if (preset == HZ_KEY_LENS_FN) return S5_KEY_ID_LENS_FN;
    if (preset == HZ_KEY_DISP)    return S5_KEY_ID_DISP;
    return 0u;
}

/* ========================= 4 路安全实时镜头焦距读取 (对齐 0x0665EEA0) ========================= */

static void hz_read_lens_telemetry(uint16_t *out_fx10, uint16_t *out_fmin, uint16_t *out_fmax) {
    uint16_t fmax = hz_rd16(VA_LENS_FOCAL_MAX_U16);
    uint16_t fmin = hz_rd16(VA_LENS_FOCAL_MIN_U16);
    uint16_t fx10 = 0u;

    /* 路径 1 (0x0665EF20 正常取景主分支): *(0x08E21ED8 + 0x04) -> [+0x0E] (0.1 mm) */
    uint32_t p_live = hz_rd32(VA_LENS_LIVE_OBJ_BASE + 4u);
    if (hz_is_valid_dram_ptr(p_live)) {
        uint16_t v = hz_rd16(p_live + 0x0Eu);
        if (v >= 50u && v <= 20000u) {
            fx10 = v;
        }
        if (fmin == 0u || fmax == 0u) {
            uint16_t pmin = hz_rd16(p_live + 0x0Au);
            uint16_t pmax = hz_rd16(p_live + 0x0Cu);
            if (pmin > 0u && pmax >= pmin && pmax <= 2000u) {
                fmin = pmin;
                fmax = pmax;
            }
        }
    }

    /* 路径 2 (0x0665EF06 备选对象指针): *(0x090C5D30 + 0x4E4) -> [+0x06] (0.1 mm) */
    if (fx10 == 0u) {
        uint32_t p_alt = hz_rd32(VA_LENS_FOCAL_ALT_PTR);
        if (hz_is_valid_dram_ptr(p_alt)) {
            uint16_t v = hz_rd16(p_alt + 0x06u);
            if (v >= 50u && v <= 20000u) fx10 = v;
        }
    }

    /* 路径 3 (0x0665EEF2 兼容字段): 0x090C5D30 + 0x4EE (0.1 mm) */
    if (fx10 == 0u) {
        uint16_t v = hz_rd16(VA_LENS_FOCAL_X10_U16);
        if (v >= 50u && v <= 20000u) fx10 = v;
    }

    /* 路径 4 (0x0665EEC4 整毫米分支): *(0x08E21ED8 + 0x50) -> [+0x10] (mm -> 0.1 mm) */
    if (fx10 == 0u) {
        uint32_t p_mm = hz_rd32(VA_LENS_LIVE_OBJ_BASE + 0x50u);
        if (hz_is_valid_dram_ptr(p_mm)) {
            uint16_t v_mm = hz_rd16(p_mm + 0x10u);
            if (v_mm >= 5u && v_mm <= 2000u) fx10 = (uint16_t)(v_mm * 10u);
        }
    }

    *out_fx10 = fx10;
    *out_fmin = fmin;
    *out_fmax = fmax;
}

static int hz_is_over4k_video_configured(void) {
    if (hz_rd8(VA_HDMI_RAW_EN_U8) != 0u) return 1;
    uint16_t qid = hz_rd16(VA_VIDEO_CUR_QID_U16);
    if (qid == 0u) qid = hz_rd16(VA_VIDEO_MOV_QID_U16);
    return hz_is_over4k_video_qid(qid);
}

/* 判定当前是否处于 >4K 满宽视频模式（6K OG / 5.9K / 5.4K / HDMI RAW）或拍照档正按红点起录 >4K 视频：
 * 传感器满宽读出下注入 Ex-Tele >1.00x 会导致 Venus Engine ISP/编码器死锁，必须自动透传原厂 1.00x。 */
static int hz_is_over4k_video_blocked(void) {
    if (!hz_is_over4k_video_configured()) {
        s_over4k_rec_guard = 0u;
        return 0;
    }
    if ((hz_rd8(VA_OSD_VIDEO_MODE_U8) & 0x04u) != 0u ||
        hz_rd8(VA_OSD_MOVIE_REC_U8) != 0u) {
        return 1;
    }
    if (s_over4k_rec_guard) {
        uint32_t now = (s_sys && s_sys->tick_ms) ? s_sys->tick_ms() : 0u;
        if ((uint32_t)(now - s_over4k_guard_ms) < HZ_OVER4K_REC_GUARD_MS) {
            return 1;
        }
        s_over4k_rec_guard = 0u;
    }
    return 0;
}

static uint32_t hz_compute_target_q10(void) {
    int32_t mode = s_mode;
    if (mode == HZ_MODE_OFF) {
        s_active_q10 = HZ_Q10_ONE;
        return HZ_Q10_ONE;
    }

    /* 始终刷新镜头实时遥测，确保 Crop 录像锁倍或 >4K 视频安全回退期间 HUD 焦距显示不冻结 */
    uint16_t focal_x10 = 0u, fmin = 0u, fmax = 0u;
    hz_read_lens_telemetry(&focal_x10, &fmin, &fmax);
    s_last_focal_x10 = focal_x10;
    s_last_fmin      = fmin;
    s_last_fmax      = fmax;

    /* >4K 满宽视频（6K OG / 5.9K / 5.4K / HDMI RAW）硬件不支持 Ex-Tele 裁切，强制透传 1.00x 防死锁 */
    if (hz_is_over4k_video_blocked()) {
        s_active_q10 = HZ_Q10_ONE;
        return HZ_Q10_ONE;
    }

    /* 录像锁倍仅锁定手动裁切模式 (Crop)；混合变焦 (Hybrid) 录制中始终跟随镜头变焦环实时联动，
     * 避免广角起录拧向长焦不裁切、或长焦起录回拧广角被卡死在裁切倍率的问题。 */
    if (s_rec_lock && mode == HZ_MODE_CROP && hz_rd8(VA_OSD_MOVIE_REC_U8) != 0u) {
        uint32_t held = s_active_q10;
        if (held < HZ_Q10_ONE) held = HZ_Q10_ONE;
        if (held > HZ_Q10_MAX) held = HZ_Q10_MAX;
        return held;
    }

    uint32_t q10 = hz_compute_q10(mode, s_target_pct, focal_x10, fmin, fmax);
    s_active_q10 = q10;
    return q10;
}

/* ========================= 8 处 32-bit BL Hook 回调 (0 Inline Hook) ========================= */

static uint32_t hz_ex_ratio_dispatch(uint32_t idx, const void *arg) {
    fn_calc_ratio_t orig = (fn_calc_ratio_t)s_next_ex_fn[idx];
    uint32_t stock = orig ? orig(arg) : HZ_Q10_ONE;
    if (s_deinited || s_hooks_quiesce || s_mode == HZ_MODE_OFF) {
        return stock;
    }
    if (idx == 0u) s_lv_hits++;
    uint32_t target = hz_compute_target_q10();
    return (target > stock) ? target : stock;
}

static uint32_t hz_hook_ex_lv(const void *arg) { return hz_ex_ratio_dispatch(0u, arg); }

static uint32_t hz_hook_ex_box2(const void *arg) {
    /* 0x0653D6E0 栈帧布局（启动已校验 0xB570/0x460D 指纹）：
     * push {r4, r5, r6, lr}; sub sp, #56; arg = sp + 44 -> saved lr 位于 arg + 24。
     * 静态拍照路径 (0x067991CC / 0x067992AE) 已由 0x067425A6/0x06743044 完成 1 次裁切，
     * 此处仅对取景/视频放行 eff_q10，拍照调用者透传原厂 1.00x，彻底消除 r² 叠加！ */
    if (arg) {
        uint32_t arg_va = (uint32_t)(uintptr_t)arg;
        if (hz_is_valid_dram_ptr(arg_va)) {
            uint32_t caller_lr = hz_rd32(arg_va + 24u);
            if (hz_is_still_box2_caller(caller_lr)) {
                fn_calc_ratio_t orig = (fn_calc_ratio_t)s_next_ex_fn[1u];
                return orig ? orig(arg) : HZ_Q10_ONE;
            }
        }
    }
    return hz_ex_ratio_dispatch(1u, arg);
}

static uint32_t hz_hook_ex_shared(const void *arg) { return hz_ex_ratio_dispatch(2u, arg); }
static uint32_t hz_hook_ex_af(const void *arg)     { return hz_ex_ratio_dispatch(3u, arg); }

static void *const HZ_EXTELE_CALLBACKS[HZ_EXTELE_BL_COUNT] = {
    (void *)hz_hook_ex_lv,
    (void *)hz_hook_ex_box2,
    (void *)hz_hook_ex_shared,
    (void *)hz_hook_ex_af,
};

/* 0x067425A6 & 0x06743044 -> BL 0x067422B2(size_code, arg1, ratio_q10, arg3, out_desc) */
static void hz_jpeg_desc_dispatch(uint32_t idx, uint32_t size_code, uint32_t arg1,
                                  uint32_t ratio_q10, uint32_t arg3,
                                  void *out_desc) {
    fn_jpeg_desc_t orig = (fn_jpeg_desc_t)s_next_jpeg_fn[idx];
    if (!orig) return;

    if (s_deinited || s_hooks_quiesce || s_mode == HZ_MODE_OFF) {
        orig(size_code, arg1, ratio_q10, arg3, out_desc);
        return;
    }

    uint32_t target = hz_compute_target_q10();
    uint32_t eff_q10 = (target > ratio_q10) ? target : ratio_q10;
    s_last_cap_q10  = eff_q10;
    s_last_cap_fx10 = s_last_focal_x10;
    __asm__ volatile("dmb ish" ::: "memory");

    if (eff_q10 <= HZ_Q10_ONE) {
        orig(size_code, arg1, ratio_q10, arg3, out_desc);
        return;
    }

    orig(size_code, arg1, eff_q10, arg3, out_desc);
    s_jpeg_hits++;

    if (!out_desc || !hz_is_valid_any_dram_ptr((uint32_t)(uintptr_t)out_desc)) return;
    uint8_t *desc_b = (uint8_t *)out_desc;
    uint16_t orig_w = hz_rd16_unaligned(desc_b + 4u);
    uint16_t orig_h = hz_rd16_unaligned(desc_b + 6u);

    uint16_t new_w = orig_w, new_h = orig_h, sc_w = orig_w, sc_h = orig_h;
    if (hz_compute_crop_dims(s_crop_style, orig_w, orig_h, eff_q10,
                             &new_w, &new_h, &sc_w, &sc_h)) {
        /* 同步更新 +0x00/+0x02、+0x04/+0x06 与 +0x08/+0x0A 三对宽高（任意对齐安全） */
        hz_wr16_unaligned(desc_b + 0u,  new_w);
        hz_wr16_unaligned(desc_b + 2u,  new_h);
        hz_wr16_unaligned(desc_b + 4u,  new_w);
        hz_wr16_unaligned(desc_b + 6u,  new_h);
        hz_wr16_unaligned(desc_b + 8u,  sc_w);
        hz_wr16_unaligned(desc_b + 10u, sc_h);
        s_last_jpeg_w = new_w;
        s_last_jpeg_h = new_h;
    } else {
        s_last_jpeg_w = orig_w;
        s_last_jpeg_h = orig_h;
    }
}

static void hz_hook_jpeg_single(uint32_t sc, uint32_t a1, uint32_t q10, uint32_t a3, void *od) {
    hz_jpeg_desc_dispatch(0u, sc, a1, q10, a3, od);
}

static void hz_hook_jpeg_alt(uint32_t sc, uint32_t a1, uint32_t q10, uint32_t a3, void *od) {
    hz_jpeg_desc_dispatch(1u, sc, a1, q10, a3, od);
}

static void *const HZ_JPEG_CALLBACKS[HZ_JPEG_BL_COUNT] = {
    (void *)hz_hook_jpeg_single,
    (void *)hz_hook_jpeg_alt,
};

/* ========================= EXIF 0xA405 (35mm 等效焦距) 写入钩子 ========================= */

static uint32_t hz_hook_exif_35mm_hdr(void *dst, const void *tag_entry, uint32_t endian) {
    uint16_t tag_id = 0u;
    if (tag_entry && hz_is_valid_any_dram_ptr((uint32_t)(uintptr_t)tag_entry)) {
        tag_id = hz_rd16_unaligned(tag_entry);
    }
    if (!s_deinited && !s_hooks_quiesce && tag_id == EXIF_TAG_FOCAL_35MM) {
        s_exif_a405_dst   = (uint32_t)(uintptr_t)dst;
        s_exif_a405_armed = 1u;
    } else {
        s_exif_a405_armed = 0u;
        s_exif_a405_dst   = 0u;
    }
    fn_exif_hdr_t orig = (fn_exif_hdr_t)s_next_exif_hdr;
    return orig ? orig(dst, tag_entry, endian) : 0u;
}

static uint32_t hz_hook_exif_35mm_val(void *dst, const void *src, uint32_t type,
                                      uint32_t count, uint32_t endian) {
    uint8_t  is_a405   = s_exif_a405_armed;
    uint32_t armed_dst = s_exif_a405_dst;
    s_exif_a405_armed  = 0u;
    s_exif_a405_dst    = 0u;

    fn_exif_val_t orig = (fn_exif_val_t)s_next_exif_val;
    if (!orig) return 0u;

    uint32_t cur_dst = (uint32_t)(uintptr_t)dst;
    int dst_ok = (armed_dst != 0u) && ((uint32_t)(cur_dst - armed_dst) <= 16u);

    if (is_a405 && dst_ok && !s_deinited && !s_hooks_quiesce && s_mode != HZ_MODE_OFF &&
        src && type == 3u && count == 1u &&
        hz_is_valid_any_dram_ptr((uint32_t)(uintptr_t)src)) {
        uint32_t q10 = s_last_cap_q10;
        if (q10 <= HZ_Q10_ONE) q10 = hz_compute_target_q10();
        uint16_t orig_mm = hz_rd16_unaligned(src);
        uint16_t fx10 = s_last_cap_fx10 ? s_last_cap_fx10 : s_last_focal_x10;
        uint16_t eq_u16 = hz_compute_exif_35mm(orig_mm, fx10, q10);
        if (eq_u16 > 0u) {
            return orig(dst, &eq_u16, type, count, endian);
        }
    }
    return orig(dst, src, type, count, endian);
}

/* ========================= 指纹校验、PB3 延迟自愈与安全拆卸 ========================= */

static void hz_stop_pb3_timer(void) {
    if (s_sched && s_sched->del_timer && s_pb3_timer_h != S5_SCHED_INVALID_HANDLE) {
        (void)s_sched->del_timer(s_pb3_timer_h);
        s_pb3_timer_h = S5_SCHED_INVALID_HANDLE;
    }
}

static int hz_verify_prog_fingerprints(void) {
    if (!hz_match_hw2(VA_FN_EXTELE_BOX2, FP_BOX2_HW1, FP_BOX2_HW2)) return 0;
    if (!hz_match_hw2(VA_FN_CALC_RATIO,  FP_CALC_HW1, FP_CALC_HW2)) return 0;
    if (!hz_match_hw2(VA_FN_JPEG_DESC,   FP_JPEG_HW1, FP_JPEG_HW2)) return 0;
    for (uint32_t i = 0u; i < HZ_EXTELE_BL_COUNT; ++i) {
        if (!hz_is_thumb_bl_or_stock(HZ_EXTELE_BL_SITES[i].va,
                                     HZ_EXTELE_BL_SITES[i].hw1,
                                     HZ_EXTELE_BL_SITES[i].hw2))
            return 0;
    }
    for (uint32_t i = 0u; i < HZ_JPEG_BL_COUNT; ++i) {
        if (!hz_is_thumb_bl_or_stock(HZ_JPEG_BL_SITES[i].va,
                                     HZ_JPEG_BL_SITES[i].hw1,
                                     HZ_JPEG_BL_SITES[i].hw2))
            return 0;
    }
    return 1;
}

static int hz_try_install_pb3_exif_hooks(void) {
    if (s_pb3_installed) return 1;
    if (!s_hook || !s_hook->hook_bl || s_deinited || s_mode == HZ_MODE_OFF) return 0;

    /* 强检 07_postboot3.bin 已加载魔数 ("LOAD") 及 5 处原厂指纹，未加载或失配时零写入 */
    if (hz_rd32(S5_PB3_BASE_ADDR) != S5_PB3_LOAD_MAGIC) return 0;
    if (!hz_match_hw2(VA_FN_EXIF_WRITER, FP_PB3_WRITER_HW1, FP_PB3_WRITER_HW2)) return 0;
    if (!hz_match_hw2(VA_FN_EXIF_HDR,    FP_PB3_HDR_FN_HW1, FP_PB3_HDR_FN_HW2)) return 0;
    if (!hz_match_hw2(VA_FN_EXIF_VAL,    FP_PB3_VAL_FN_HW1, FP_PB3_VAL_FN_HW2)) return 0;
    if (!hz_is_thumb_bl_or_stock(VA_BL_EXIF_35MM_HDR, FP_PB3_BL_HDR_HW1, FP_PB3_BL_HDR_HW2)) return 0;
    if (!hz_is_thumb_bl_or_stock(VA_BL_EXIF_35MM_VAL, FP_PB3_BL_VAL_HW1, FP_PB3_BL_VAL_HW2)) return 0;

    if (s_hook->hook_bl(VA_BL_EXIF_35MM_HDR, (void *)hz_hook_exif_35mm_hdr,
                        &s_hook_exif_hdr_id, &s_next_exif_hdr) != S5_HOOK_OK ||
        s_hook_exif_hdr_id == S5_HOOK_INVALID_ID) {
        s_hook_exif_hdr_id = S5_HOOK_INVALID_ID;
        return 0;
    }
    if (s_hook->hook_bl(VA_BL_EXIF_35MM_VAL, (void *)hz_hook_exif_35mm_val,
                        &s_hook_exif_val_id, &s_next_exif_val) != S5_HOOK_OK ||
        s_hook_exif_val_id == S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hook_exif_hdr_id);
        s_hook_exif_hdr_id = S5_HOOK_INVALID_ID;
        s_hook_exif_val_id = S5_HOOK_INVALID_ID;
        s_exif_a405_armed  = 0u;
        s_exif_a405_dst    = 0u;
        return 0;
    }

    s_pb3_installed = 1u;
    hz_stop_pb3_timer();
    return 1;
}

static void hz_pb3_retry_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    if (s_deinited || !s_hooks_installed || s_mode == HZ_MODE_OFF || s_pb3_installed) {
        hz_stop_pb3_timer();
        return;
    }
    (void)hz_try_install_pb3_exif_hooks();
}

static void hz_set_dial_armed(uint8_t armed) {
    if (s_mode == HZ_MODE_OFF || s_deinited) armed = 0u;
    s_dial_armed = armed ? 1u : 0u;
    if (s_key && s_key->set_active) {
        int en = s_dial_armed ? 1 : 0;
        if (s_key_dial_l != S5_KEY_INVALID_HANDLE)       (void)s_key->set_active(s_key_dial_l, en);
        if (s_key_dial_r != S5_KEY_INVALID_HANDLE)       (void)s_key->set_active(s_key_dial_r, en);
        if (s_key_reset_center != S5_KEY_INVALID_HANDLE) (void)s_key->set_active(s_key_reset_center, en);
    }
}

static void hz_uninstall_all_hooks(int fast_power_off) {
    hz_stop_pb3_timer();
    s_hooks_quiesce   = 1u;
    s_exif_a405_armed = 0u;
    s_exif_a405_dst   = 0u;
    __asm__ volatile("dsb sy" ::: "memory");

    if (s_hook && s_hook->hook_remove) {
        for (uint32_t i = 0u; i < HZ_EXTELE_BL_COUNT; ++i) {
            if (s_hook_ex_ids[i] != S5_HOOK_INVALID_ID) {
                (void)s_hook->hook_remove(s_hook_ex_ids[i]);
                s_hook_ex_ids[i] = S5_HOOK_INVALID_ID;
            }
        }
        for (uint32_t i = 0u; i < HZ_JPEG_BL_COUNT; ++i) {
            if (s_hook_jpeg_ids[i] != S5_HOOK_INVALID_ID) {
                (void)s_hook->hook_remove(s_hook_jpeg_ids[i]);
                s_hook_jpeg_ids[i] = S5_HOOK_INVALID_ID;
            }
        }
        if (s_hook_exif_hdr_id != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_hook_exif_hdr_id);
            s_hook_exif_hdr_id = S5_HOOK_INVALID_ID;
        }
        if (s_hook_exif_val_id != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_hook_exif_val_id);
            s_hook_exif_val_id = S5_HOOK_INVALID_ID;
        }
    }

    s_hooks_installed = 0u;
    s_pb3_installed   = 0u;
    __asm__ volatile("dsb sy" ::: "memory");

    /* 关机路径严禁阻塞睡眠；运行时关闭 / DevLink 热卸载先让出短时间片排空在途调用。
     * s_next_* 始终指向常驻原厂固件目标，刻意不在此处清零，彻底消除他核尾调用空指针窗口
     * （下次 hook_bl 会覆写槽位，热卸载由 Core 静默完成后统一清零整段 .bss）。 */
    if (!fast_power_off) {
        if (s_sys && s_sys->yield_ms) s_sys->yield_ms(10u);
        if (!s_deinited) s_hooks_quiesce = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

static int hz_install_hooks(void) {
    if (!s_hook || !s_hook->hook_bl || s_deinited) return -1;
    if (s_hooks_installed) {
        if (!s_pb3_installed) (void)hz_try_install_pb3_exif_hooks();
        return 0;
    }
    if (!hz_verify_prog_fingerprints()) {
        S5_SYS_LOG(s_sys, "[hzoom] stock V2.90 fingerprint mismatch, refusing hook install\n");
        return -4;
    }

    s_hooks_quiesce = 0u;
    __asm__ volatile("dmb ish" ::: "memory");

    for (uint32_t i = 0u; i < HZ_EXTELE_BL_COUNT; ++i) {
        int rc = s_hook->hook_bl(HZ_EXTELE_BL_SITES[i].va,
                                 HZ_EXTELE_CALLBACKS[i],
                                 &s_hook_ex_ids[i],
                                 &s_next_ex_fn[i]);
        if (rc != S5_HOOK_OK || s_hook_ex_ids[i] == S5_HOOK_INVALID_ID) {
            hz_uninstall_all_hooks(0);
            return -2;
        }
    }
    for (uint32_t i = 0u; i < HZ_JPEG_BL_COUNT; ++i) {
        int rc = s_hook->hook_bl(HZ_JPEG_BL_SITES[i].va,
                                 HZ_JPEG_CALLBACKS[i],
                                 &s_hook_jpeg_ids[i],
                                 &s_next_jpeg_fn[i]);
        if (rc != S5_HOOK_OK || s_hook_jpeg_ids[i] == S5_HOOK_INVALID_ID) {
            hz_uninstall_all_hooks(0);
            return -3;
        }
    }

    s_hooks_installed = 1u;

    /* 07_postboot3 EXIF 0xA405 钩子：就绪即挂，未就绪则通过 S5SchedSvc 轻量延迟自愈 */
    if (!hz_try_install_pb3_exif_hooks() &&
        s_sched && s_sched->add_timer && s_pb3_timer_h == S5_SCHED_INVALID_HANDLE) {
        s_pb3_timer_h = s_sched->add_timer(HZ_PB3_RETRY_MS, hz_pb3_retry_timer_cb, 0);
    }

    return 0;
}

static void hz_sync_hud_vis(void) {
    if (!s_ui || !s_ui->set_hud_visible || s_hud_handle == S5_UI_INVALID_HANDLE) return;
    int vis = (!s_deinited && s_mode != HZ_MODE_OFF && (s_hud_enable || s_dial_armed)) ? 1 : 0;
    (void)s_ui->set_hud_visible(s_hud_handle, vis);
}

static void hz_sync_state(void) {
    if (s_deinited || s_mode == HZ_MODE_OFF) {
        s_active_q10   = HZ_Q10_ONE;
        s_last_cap_q10 = HZ_Q10_ONE;
        hz_set_dial_armed(0u);
        if (s_hooks_installed || s_pb3_installed) {
            hz_uninstall_all_hooks(0);
        } else {
            hz_stop_pb3_timer();
        }
        hz_sync_hud_vis();
        return;
    }
    if (!s_hooks_installed) {
        if (hz_install_hooks() != 0) {
            s_mode       = HZ_MODE_OFF;
            s_active_q10 = HZ_Q10_ONE;
            hz_set_dial_armed(0u);
            hz_sync_hud_vis();
            return;
        }
    }
    (void)hz_compute_target_q10();
    hz_sync_hud_vis();
}

/* ========================= 按下切换调倍态 + 一键归 1.00x + 自定义快捷键 ========================= */

static void hz_reset_to_1x(void) {
    if (s_deinited) return;
    if (s_rec_lock && hz_rd8(VA_OSD_MOVIE_REC_U8) != 0u) return;
    s_target_pct = HZ_PCT_MIN;
    (void)hz_compute_target_q10();
    hz_set_dial_armed(0u);
    hz_sync_hud_vis();
    if (s_boot_ready && s_ui && s_ui->mark_cfg_dirty) {
        s_ui->mark_cfg_dirty();
    }
}

static int hz_on_toggle_armed_action(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (s_deinited || s_mode == HZ_MODE_OFF || !ev) return S5_KEY_PASS;
    if (s_ui && s_ui->is_open && s_ui->is_open()) return S5_KEY_PASS;
    if (hz_is_over4k_video_blocked()) {
        hz_set_dial_armed(0u);
        return S5_KEY_PASS;
    }

    /* 通道 A：长按快捷键 (>=500ms) 直接一键归 1.00x 并退出调倍态 */
    if ((ev->ev_flags & S5_KEY_EV_LONG_PRESS) != 0u) {
        hz_reset_to_1x();
        return S5_KEY_CONSUME;
    }
    if ((ev->ev_flags & S5_KEY_EV_PRESS) == 0u) return S5_KEY_PASS;

    hz_set_dial_armed(s_dial_armed ? 0u : 1u);
    hz_sync_hud_vis();
    return S5_KEY_CONSUME;
}

static int hz_on_toggle_fallback_key(void *ctx, const S5KeyEvent *ev) {
    if (!ev || s_deinited || s_mode == HZ_MODE_OFF) return S5_KEY_PASS;
    uint32_t want = hz_preset_to_key_id(s_hotkey_preset);
    if (want == 0u || ev->key_id != want) return S5_KEY_PASS;
    return hz_on_toggle_armed_action(ctx, ev);
}

static int hz_key_reset_center(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    if (s_deinited || !s_dial_armed || s_mode == HZ_MODE_OFF) return S5_KEY_PASS;
    if (s_ui && s_ui->is_open && s_ui->is_open()) {
        hz_set_dial_armed(0u);
        return S5_KEY_PASS;
    }
    /* 通道 B：调倍态下点按 MENU/SET 中键，0.1s 秒回 1.00x 并自动归还拨轮 */
    hz_reset_to_1x();
    return S5_KEY_CONSUME;
}

static int hz_on_dial_step(int32_t delta_pct) {
    if (s_deinited || !s_dial_armed || s_mode == HZ_MODE_OFF) return S5_KEY_PASS;
    if (s_ui && s_ui->is_open && s_ui->is_open()) {
        hz_set_dial_armed(0u);
        return S5_KEY_PASS;
    }
    if (s_rec_lock && hz_rd8(VA_OSD_MOVIE_REC_U8) != 0u) return S5_KEY_CONSUME;

    int32_t next = s_target_pct + delta_pct;
    if (next < HZ_PCT_MIN) next = HZ_PCT_MIN;
    if (next > HZ_PCT_MAX) next = HZ_PCT_MAX;
    if (next != s_target_pct) {
        s_target_pct = next;
        (void)hz_compute_target_q10();
        if (s_boot_ready && s_ui && s_ui->mark_cfg_dirty) s_ui->mark_cfg_dirty();
    }
    return S5_KEY_CONSUME;
}

static int hz_key_dial_left(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    return hz_on_dial_step(-HZ_PCT_STEP);
}

static int hz_key_dial_right(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    return hz_on_dial_step(HZ_PCT_STEP);
}

static int hz_key_movie_guard(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    /* 永不消费原厂红点录像键：仅当配置为 >4K 视频时，抢在固件初始化 6K/5.9K 编码管线前归 1.00x */
    if (!s_deinited && s_mode != HZ_MODE_OFF && hz_is_over4k_video_configured()) {
        s_over4k_guard_ms  = (s_sys && s_sys->tick_ms) ? s_sys->tick_ms() : 0u;
        s_over4k_rec_guard = 1u;
        s_active_q10       = HZ_Q10_ONE;
        hz_set_dial_armed(0u);
        __asm__ volatile("dmb ish" ::: "memory");
    }
    return S5_KEY_PASS;
}

static void hz_register_keys(void) {
    if (!s_key || !s_key->register_hook) return;

    /* 1. 接入 Luminol 全局按键动作表 (短按切换调倍态 / 长按 500ms 一键归 1.00x) */
    if (s_key->register_action) {
        static const S5KeyActionSpec act_spec = {
            .plugin_fourcc   = FOURCC_HZOM,
            .action_id       = 1u,
            .long_press_ms   = 500u,
            .label           = "hz.act_toggle",
            .default_key_id  = S5_KEY_ID_FN2,
            .default_hold_id = 0u,
            .scope_mask      = S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask         = S5_KEY_EV_PRESS | S5_KEY_EV_LONG_PRESS,
            .priority        = 55,
            .ctx             = 0,
            .on_action       = hz_on_toggle_armed_action,
        };
        s_act_toggle_h = s_key->register_action(&act_spec);
    } else {
        static const S5KeyHookSpec fb_spec = {
            .plugin_fourcc = FOURCC_HZOM,
            .key_id        = S5_KEY_ID_ANY,
            .scope_mask    = S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask       = S5_KEY_EV_PRESS | S5_KEY_EV_LONG_PRESS,
            .priority      = 55,
            .ctx           = 0,
            .on_key        = hz_on_toggle_fallback_key,
            .long_press_ms = 500u,
        };
        s_key_toggle_fb_h = s_key->register_hook(&fb_spec);
    }

    /* 2. 后拨轮与 MENU/SET 一键归 1x 回调：平时关闭 (active=0)，仅在 s_dial_armed=1 后接管 */
    static const S5KeyHookSpec b_left = {
        .plugin_fourcc = FOURCC_HZOM,
        .key_id        = S5_KEY_ID_REAR_DIAL_L,
        .scope_mask    = S5_KEY_SCOPE_LIVEVIEW,
        .ev_mask       = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT,
        .priority      = 60,
        .ctx           = 0,
        .on_key        = hz_key_dial_left,
        .hold_key_id   = 0u,
    };
    static const S5KeyHookSpec b_right = {
        .plugin_fourcc = FOURCC_HZOM,
        .key_id        = S5_KEY_ID_REAR_DIAL_R,
        .scope_mask    = S5_KEY_SCOPE_LIVEVIEW,
        .ev_mask       = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT,
        .priority      = 60,
        .ctx           = 0,
        .on_key        = hz_key_dial_right,
        .hold_key_id   = 0u,
    };
    static const S5KeyHookSpec b_center = {
        .plugin_fourcc = FOURCC_HZOM,
        .key_id        = S5_KEY_ID_CENTER,
        .scope_mask    = S5_KEY_SCOPE_LIVEVIEW,
        .ev_mask       = S5_KEY_EV_PRESS,
        .priority      = 60,
        .ctx           = 0,
        .on_key        = hz_key_reset_center,
        .hold_key_id   = 0u,
    };
    s_key_dial_l       = s_key->register_hook(&b_left);
    s_key_dial_r       = s_key->register_hook(&b_right);
    s_key_reset_center = s_key->register_hook(&b_center);
    hz_set_dial_armed(0u);

    /* 3. 红点录像键只读哨兵（S5_KEY_PASS）：拍照档已裁切时按红点起录 >4K 视频，抢先退回 1.00x 防死锁 */
    static const S5KeyHookSpec b_movie = {
        .plugin_fourcc = FOURCC_HZOM,
        .key_id        = S5_KEY_ID_MOVIE,
        .scope_mask    = S5_KEY_SCOPE_LIVEVIEW,
        .ev_mask       = S5_KEY_EV_PRESS,
        .priority      = 10,
        .ctx           = 0,
        .on_key        = hz_key_movie_guard,
        .hold_key_id   = 0u,
    };
    s_key_movie_guard = s_key->register_hook(&b_movie);
}

/* ========================= OpenVG LiveView HUD 渲染 (严格 960x640 视口内) ========================= */

static void hz_hud_render(void *ctx, int32_t surf_w, int32_t surf_h) {
    (void)ctx;
    if (!s_ui || !s_ui->gfx_fill_rrect || !s_ui->gfx_draw_text || s_deinited || s_mode == HZ_MODE_OFF)
        return;
    if (surf_w < 64 || surf_h < 64) return;
    if (s_ui->is_open && s_ui->is_open()) {
        if (s_dial_armed) hz_set_dial_armed(0u);
        return;
    }
    if (s_key && s_key->is_live_shooting_view && !s_key->is_live_shooting_view()) {
        if (s_dial_armed) hz_set_dial_armed(0u);
        return;
    }
    if (!s_hud_enable && !s_dial_armed) return;

    int32_t vp_w = (surf_w > 960) ? 960 : surf_w;
    int32_t vp_h = (surf_h > 640) ? 640 : surf_h;

    int over4k_blk = hz_is_over4k_video_blocked();
    if (over4k_blk && s_dial_armed) hz_set_dial_armed(0u);
    uint32_t q10 = hz_compute_target_q10();
    uint32_t f_x10 = (uint32_t)s_last_focal_x10;
    uint32_t eq_mm = 0u;
    if (f_x10 > 0u && f_x10 <= 20000u) {
        eq_mm = ((f_x10 * q10) + 5120u) / 10240u;
    }

    char line[64];
    uint32_t pos = 0u;
    line[0] = '\0';
    s5_str_append(line, &pos, sizeof(line), (s_mode == HZ_MODE_HYBRID) ? "HZ " : "CZ ");
    if (eq_mm > 0u) {
        s5_str_append_u32(line, &pos, sizeof(line), eq_mm);
        s5_str_append(line, &pos, sizeof(line), "mm ");
    }
    hz_append_q10_x(line, &pos, sizeof(line), q10);
    if (over4k_blk) {
        s5_str_append(line, &pos, sizeof(line), " [>4K]");
    } else if (s_dial_armed) {
        if (s_mode == HZ_MODE_HYBRID) {
            s5_str_append(line, &pos, sizeof(line), " [MAX:");
            hz_append_q10_x(line, &pos, sizeof(line), hz_pct_to_q10(s_target_pct));
            s5_str_append(line, &pos, sizeof(line), S5_UI_TR(s_ui, "hz.hud_dial_hyb_end"));
        } else {
            s5_str_append(line, &pos, sizeof(line), S5_UI_TR(s_ui, "hz.hud_dial_crop"));
        }
    } else if (s_rec_lock && s_mode == HZ_MODE_CROP && hz_rd8(VA_OSD_MOVIE_REC_U8) != 0u) {
        s5_str_append(line, &pos, sizeof(line), " [LOCK]");
    }

    int32_t tw = s_ui->gfx_measure_text ? s_ui->gfx_measure_text(1u, line) : 0;
    if (tw < 88) tw = 88;
    int32_t pw = tw + 26;
    if (pw > vp_w - 24) pw = vp_w - 24;
    if (pw < 40) return;

    /* 与 dualiso.c 使用相同 16:9 画面区基准 (vid_y0 = 50 @ 960x640)，落位于右上角第二行：
     * dualiso 占用 y = vid_y0 + 8 (58..88)，hzoom 占用 y = vid_y0 + 46 (96..126)，留 8px 清晰间距。 */
    int32_t vid_h = (vp_w * 9) / 16;
    if (vid_h > vp_h) vid_h = vp_h;
    int32_t vid_y0 = (vp_h - vid_h) / 2;

    int32_t ph = 30;
    int32_t px = vp_w - pw - 18;
    if (px < 12) px = 12;
    int32_t py = (vp_h >= 200) ? (vid_y0 + 46) : 44;

    /* 避让右上角活跃硬件波形图/矢量示波器（并与 dualiso 的 wy+wh+8 保持 8px 错行，三者同开零重叠） */
    uint32_t wfm_type = hz_rd32(VA_WFM_ACTIVE_TYPE_U32);
    if (wfm_type == 1u || wfm_type == 2u) {
        int32_t wx = (int32_t)hz_rd32(VA_WFM_RECT_X_U32);
        int32_t wy = (int32_t)hz_rd32(VA_WFM_RECT_Y_U32);
        int32_t ww = (int32_t)hz_rd32(VA_WFM_RECT_W_U32);
        int32_t wh = (int32_t)hz_rd32(VA_WFM_RECT_H_U32);
        if (ww > 0 && wh > 0 &&
            px < wx + ww && px + pw > wx &&
            py < wy + wh && py + ph > wy) {
            int32_t below = wy + wh + 46;
            if (below + ph <= vp_h - 12) {
                py = below;
            } else if (wy + wh + 8 + ph <= vp_h - 12) {
                py = wy + wh + 8;
            } else if (wx - pw - 12 >= 12) {
                px = wx - pw - 12;
            }
        }
    }

    if (px + pw > vp_w - 2) px = vp_w - pw - 2;
    if (px < 2) px = 2;
    if (py + ph > vp_h - 2) py = vp_h - ph - 2;
    if (py < 2) py = 2;

    uint32_t bg_col  = s_dial_armed ? RGBA_PILL_BG_ARMED : RGBA_PILL_BG;
    uint32_t bd_col  = s_dial_armed ? RGBA_AMBER : RGBA_PILL_BD;
    uint32_t dot_col = (s_dial_armed || q10 > HZ_Q10_ONE) ? RGBA_AMBER : RGBA_CYAN;

    s_ui->gfx_fill_rrect(px - 1, py - 1, pw + 2, ph + 2, 15, bd_col);
    s_ui->gfx_fill_rrect(px, py, pw, ph, 14, bg_col);
    s_ui->gfx_fill_rrect(px + 9, py + 11, 7, 7, 4, dot_col);
    s_ui->gfx_draw_text(px + 20, py + 5, 1u,
                        (s_dial_armed || q10 > HZ_Q10_ONE) ? S5_UI_COL_AMBER : S5_UI_COL_WHITE,
                        line);
}

/* ========================= Luminol 中文菜单回调 ========================= */

static int32_t hz_get_i32(void *ctx) {
    return *(const volatile int32_t *)ctx;
}

static void hz_set_mode(void *ctx, int32_t v) {
    (void)ctx;
    if (s_deinited) return;
    if (v < 0) v = 0;
    if (v >= (int32_t)HZ_MODE_COUNT) v = (int32_t)(HZ_MODE_COUNT - 1u);
    s_mode = v;
    hz_set_dial_armed(0u);
    if (!s_boot_ready) {
        /* 启动阶段 KV 批量回放仅落入状态变量，统一延迟至 on_config_ready() 一次性校验并安装 Hook */
        return;
    }
    hz_sync_state();
    if (s_ui && s_ui->mark_cfg_dirty) s_ui->mark_cfg_dirty();
    if (s_ui && s_ui->is_open && s_ui->is_open()) {
        s_ui->invalidate();
    }
}

static void hz_set_target_pct(void *ctx, int32_t v) {
    (void)ctx;
    if (s_deinited) return;
    if (v < HZ_PCT_MIN) v = HZ_PCT_MIN;
    if (v > HZ_PCT_MAX) v = HZ_PCT_MAX;
    s_target_pct = v;
    if (!s_boot_ready) return;
    (void)hz_compute_target_q10();
    if (s_ui && s_ui->mark_cfg_dirty) s_ui->mark_cfg_dirty();
}

static int32_t hz_get_hotkey_preset(void *ctx) {
    (void)ctx;
    if (s_act_toggle_h != S5_KEY_INVALID_HANDLE && s_key && s_key->action_get_binding) {
        S5KeyBindingInfo bi;
        if (s_key->action_get_binding(s_act_toggle_h, &bi) == 0) {
            if (bi.key_id == 0u)                 return HZ_KEY_OFF;
            if (bi.key_id == S5_KEY_ID_FN2)      return HZ_KEY_FN2;
            if (bi.key_id == S5_KEY_ID_DELETE)   return HZ_KEY_FN1_DEL;
            if (bi.key_id == S5_KEY_ID_LENS_FN)  return HZ_KEY_LENS_FN;
            if (bi.key_id == S5_KEY_ID_DISP)     return HZ_KEY_DISP;
        }
    }
    return s_hotkey_preset;
}

static void hz_set_hotkey_preset(void *ctx, int32_t v) {
    (void)ctx;
    if (s_deinited) return;
    if (v < 0) v = 0;
    if (v >= HZ_KEY_COUNT) v = HZ_KEY_OFF;
    s_hotkey_preset = v;
    if (s_hotkey_preset == HZ_KEY_OFF) hz_set_dial_armed(0u);
    if (s_act_toggle_h != S5_KEY_INVALID_HANDLE && s_key && s_key->action_set_binding) {
        (void)s_key->action_set_binding(s_act_toggle_h, hz_preset_to_key_id(v), 0u);
    }
    if (s_boot_ready && s_ui && s_ui->mark_cfg_dirty) s_ui->mark_cfg_dirty();
}

static void hz_fmt_hotkey(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap == 0u) return;
    buf[0] = '\0';

    if (s_act_toggle_h != S5_KEY_INVALID_HANDLE && s_key && s_key->action_get_binding) {
        S5KeyBindingInfo bi;
        if (s_key->action_get_binding(s_act_toggle_h, &bi) == 0) {
            if (bi.key_id == 0u) {
                s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, HZ_KEY_LABELS[HZ_KEY_OFF]));
                return;
            }
            if (bi.key_id == S5_KEY_ID_FN2)          s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, HZ_KEY_LABELS[HZ_KEY_FN2]));
            else if (bi.key_id == S5_KEY_ID_DELETE)  s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, HZ_KEY_LABELS[HZ_KEY_FN1_DEL]));
            else if (bi.key_id == S5_KEY_ID_LENS_FN) s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, HZ_KEY_LABELS[HZ_KEY_LENS_FN]));
            else if (bi.key_id == S5_KEY_ID_DISP)    s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, HZ_KEY_LABELS[HZ_KEY_DISP]));
            else if (s_key->get_desc) {
                const S5KeyDesc *d = s_key->get_desc(bi.key_id);
                const char *lbl = (d && d->label && d->label[0]) ? d->label
                                : ((d && d->name) ? d->name : S5_UI_TR(s_ui, "hz.key_custom"));
                s5_str_append(buf, &pos, cap, lbl);
            } else {
                s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, "hz.key_custom"));
            }
            if (bi.has_conflict) s5_str_append_ch(buf, &pos, cap, '!');
            return;
        }
    }
    uint32_t idx = (s_hotkey_preset >= 0 && s_hotkey_preset < HZ_KEY_COUNT)
        ? (uint32_t)s_hotkey_preset : (uint32_t)HZ_KEY_FN2;
    s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, HZ_KEY_LABELS[idx]));
}

static void hz_set_crop_style(void *ctx, int32_t v) {
    (void)ctx;
    if (s_deinited) return;
    s_crop_style = (v == HZ_CROP_RATIO_ONLY) ? HZ_CROP_RATIO_ONLY : HZ_CROP_TRUE_PIXEL;
    if (s_boot_ready && s_ui && s_ui->mark_cfg_dirty) s_ui->mark_cfg_dirty();
}

static void hz_set_rec_lock(void *ctx, int32_t v) {
    (void)ctx;
    if (s_deinited) return;
    s_rec_lock = v ? 1 : 0;
    if (s_boot_ready && s_ui && s_ui->mark_cfg_dirty) s_ui->mark_cfg_dirty();
}

static void hz_set_hud_enable(void *ctx, int32_t v) {
    (void)ctx;
    if (s_deinited) return;
    s_hud_enable = v ? 1 : 0;
    if (!s_boot_ready) return;
    hz_sync_hud_vis();
    if (s_ui && s_ui->mark_cfg_dirty) s_ui->mark_cfg_dirty();
}

static void hz_fmt_target_pct(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    hz_append_q10_x(buf, &pos, cap, hz_pct_to_q10(s_target_pct));
}

static void hz_fmt_telemetry(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap == 0u) return;
    buf[0] = '\0';

    uint16_t f_x10 = 0u, fmin = 0u, fmax = 0u;
    hz_read_lens_telemetry(&f_x10, &fmin, &fmax);
    uint32_t q10 = hz_compute_target_q10();

    if (f_x10 > 0u) {
        s5_str_append_u32(buf, &pos, cap, (uint32_t)(((uint32_t)f_x10 + 5u) / 10u));
        s5_str_append(buf, &pos, cap, "mm");
    } else {
        s5_str_append(buf, &pos, cap, "--mm");
    }
    s5_str_append(buf, &pos, cap, " [");
    s5_str_append_u32(buf, &pos, cap, (uint32_t)fmin);
    s5_str_append_ch(buf, &pos, cap, '-');
    s5_str_append_u32(buf, &pos, cap, (uint32_t)fmax);
    s5_str_append(buf, &pos, cap, "] ");
    hz_append_q10_x(buf, &pos, cap, q10);
    if (s_last_jpeg_w > 0u) {
        s5_str_append_ch(buf, &pos, cap, ' ');
        s5_str_append_u32(buf, &pos, cap, (uint32_t)s_last_jpeg_w);
        s5_str_append_ch(buf, &pos, cap, 'x');
        s5_str_append_u32(buf, &pos, cap, (uint32_t)s_last_jpeg_h);
    }
}

/* ========================= ABI v3 三阶段生命周期 (on_register / on_config_ready / on_deinit) ========================= */

static void hzoom_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    int fast_poff = (reason == S5_DEINIT_POWER_OFF) ? 1 : 0;

    /* 1. 置停标 + 全屏障 */
    s_deinited      = 1u;
    s_boot_ready    = 0u;
    s_hooks_quiesce = 1u;
    __asm__ volatile("dsb sy" ::: "memory");

    /* 2. 解除调倍接管、停止延迟定时器、卸载全部 8 处 BL Hook */
    hz_set_dial_armed(0u);
    hz_uninstall_all_hooks(fast_poff);

    /* 3. 热卸载路径主动注销全部按键与 HUD 句柄（关机路径纯 RAM 快速清零） */
    if (!fast_poff && s_key) {
        if (s_key->unregister_action && s_act_toggle_h != S5_KEY_INVALID_HANDLE) {
            (void)s_key->unregister_action(s_act_toggle_h);
            s_act_toggle_h = S5_KEY_INVALID_HANDLE;
        }
        if (s_key->unregister_hook) {
            if (s_key_toggle_fb_h != S5_KEY_INVALID_HANDLE) {
                (void)s_key->unregister_hook(s_key_toggle_fb_h);
                s_key_toggle_fb_h = S5_KEY_INVALID_HANDLE;
            }
            if (s_key_dial_l != S5_KEY_INVALID_HANDLE) {
                (void)s_key->unregister_hook(s_key_dial_l);
                s_key_dial_l = S5_KEY_INVALID_HANDLE;
            }
            if (s_key_dial_r != S5_KEY_INVALID_HANDLE) {
                (void)s_key->unregister_hook(s_key_dial_r);
                s_key_dial_r = S5_KEY_INVALID_HANDLE;
            }
            if (s_key_reset_center != S5_KEY_INVALID_HANDLE) {
                (void)s_key->unregister_hook(s_key_reset_center);
                s_key_reset_center = S5_KEY_INVALID_HANDLE;
            }
            if (s_key_movie_guard != S5_KEY_INVALID_HANDLE) {
                (void)s_key->unregister_hook(s_key_movie_guard);
                s_key_movie_guard = S5_KEY_INVALID_HANDLE;
            }
        }
    }
    if (!fast_poff && s_ui && s_ui->set_hud_visible && s_hud_handle != S5_UI_INVALID_HANDLE) {
        (void)s_ui->set_hud_visible(s_hud_handle, 0);
        s_hud_handle = S5_UI_INVALID_HANDLE;
    }

    s_over4k_rec_guard = 0u;
    s_over4k_guard_ms  = 0u;
    s_active_q10       = HZ_Q10_ONE;
    s_last_cap_q10    = HZ_Q10_ONE;
    s_exif_a405_armed = 0u;
    s_exif_a405_dst   = 0u;
    s_mode            = HZ_MODE_OFF;
}

static void hzoom_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (s_deinited) return;
    s_boot_ready = 1u;
    hz_sync_state();
}

static int hzoom_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_key   = (const S5KeySvc   *)ctx->query_service(S5_SVC_KEY,   1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);

    if (!s_sys  || s_sys->struct_size  < (uint32_t)sizeof(S5SysSvc)  ||
        !s_hook || s_hook->struct_size < (uint32_t)sizeof(S5HookSvc) ||
        !s_ui   || s_ui->struct_size   < (uint32_t)sizeof(S5UiSvc)) {
        return -2;
    }
    if (s_key && s_key->struct_size < (uint32_t)sizeof(S5KeySvc)) s_key = 0;
    if (s_sched && s_sched->struct_size < (uint32_t)sizeof(S5SchedSvc)) s_sched = 0;

    s_deinited         = 0u;
    s_boot_ready       = 0u;
    s_hooks_quiesce    = 0u;
    s_hooks_installed  = 0u;
    s_pb3_installed    = 0u;
    s_dial_armed       = 0u;
    s_over4k_rec_guard = 0u;
    s_over4k_guard_ms  = 0u;
    s_mode             = HZ_MODE_OFF; /* 首次启动默认关闭；已持久化时由 on_config_ready() 自动恢复 */
    s_target_pct       = 150;
    s_hotkey_preset    = HZ_KEY_FN2;
    s_crop_style       = HZ_CROP_TRUE_PIXEL;
    s_rec_lock         = 0;
    s_hud_enable       = 1;
    s_active_q10       = HZ_Q10_ONE;
    s_last_cap_q10     = HZ_Q10_ONE;
    s_last_cap_fx10    = 0u;
    s_exif_a405_armed  = 0u;
    s_exif_a405_dst    = 0u;
    s_lv_hits          = 0u;
    s_jpeg_hits        = 0u;
    s_last_jpeg_w      = 0u;
    s_last_jpeg_h      = 0u;
    s_hud_handle       = S5_UI_INVALID_HANDLE;
    s_act_toggle_h     = S5_KEY_INVALID_HANDLE;
    s_key_toggle_fb_h  = S5_KEY_INVALID_HANDLE;
    s_key_dial_l       = S5_KEY_INVALID_HANDLE;
    s_key_dial_r       = S5_KEY_INVALID_HANDLE;
    s_key_reset_center = S5_KEY_INVALID_HANDLE;
    s_key_movie_guard  = S5_KEY_INVALID_HANDLE;
    s_pb3_timer_h      = S5_SCHED_INVALID_HANDLE;
    s_hook_exif_hdr_id = S5_HOOK_INVALID_ID;
    s_hook_exif_val_id = S5_HOOK_INVALID_ID;
    s_next_exif_hdr    = 0;
    s_next_exif_val    = 0;

    for (uint32_t i = 0u; i < HZ_EXTELE_BL_COUNT; ++i) {
        s_hook_ex_ids[i] = S5_HOOK_INVALID_ID;
        s_next_ex_fn[i]  = 0;
    }
    for (uint32_t i = 0u; i < HZ_JPEG_BL_COUNT; ++i) {
        s_hook_jpeg_ids[i] = S5_HOOK_INVALID_ID;
        s_next_jpeg_fn[i]  = 0;
    }

    (void)S5_UI_REG_TR(s_ui, k_hz_tr);

    /* 单页 7 项双语菜单（1/1 零滚动；工作模式支持 S5_UI_FLAG_PERSIST 跨关机保留） */
    S5UiHandle l1 = s_ui->add_l1_tab("hz.tab", FOURCC_HZOM);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[7] = {
        {
            .plugin_fourcc = FOURCC_HZOM, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "hz.item_mode",
            .enum_labels = HZ_MODE_LABELS, .enum_count = HZ_MODE_COUNT,
            .ctx = (void *)&s_mode, .get_val = hz_get_i32, .set_val = hz_set_mode,
        },
        {
            .plugin_fourcc = FOURCC_HZOM, .item_id = 2u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "hz.item_ratio",
            .int_min = HZ_PCT_MIN, .int_max = HZ_PCT_MAX,
            .int_step = HZ_PCT_STEP, .int_fast_step = 25,
            .ctx = (void *)&s_target_pct, .get_val = hz_get_i32, .set_val = hz_set_target_pct,
            .format_val = hz_fmt_target_pct,
        },
        {
            /* 持久化统一交由 Luminol 全局按键动作表 (s5_key_cfg_save) 管理，避免覆盖全局按键学习结果 */
            .plugin_fourcc = FOURCC_HZOM, .item_id = 8u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "hz.item_hotkey",
            .enum_labels = HZ_KEY_LABELS, .enum_count = HZ_KEY_COUNT,
            .ctx = (void *)&s_hotkey_preset, .get_val = hz_get_hotkey_preset, .set_val = hz_set_hotkey_preset,
            .format_val = hz_fmt_hotkey,
        },
        {
            .plugin_fourcc = FOURCC_HZOM, .item_id = 3u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "hz.item_crop",
            .enum_labels = HZ_CROP_LABELS, .enum_count = HZ_CROP_STYLE_COUNT,
            .ctx = (void *)&s_crop_style, .get_val = hz_get_i32, .set_val = hz_set_crop_style,
        },
        {
            /* v2.6 更换 item_id 4->9：语义从全局录像锁倍(默认ON)改为仅锁手动裁切模式(默认OFF)，避免旧 KV 误锁 */
            .plugin_fourcc = FOURCC_HZOM, .item_id = 9u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "hz.item_reclock",
            .ctx = (void *)&s_rec_lock, .get_val = hz_get_i32, .set_val = hz_set_rec_lock,
        },
        {
            .plugin_fourcc = FOURCC_HZOM, .item_id = 5u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "hz.item_hud",
            .ctx = (void *)&s_hud_enable, .get_val = hz_get_i32, .set_val = hz_set_hud_enable,
        },
        {
            .plugin_fourcc = FOURCC_HZOM, .item_id = 6u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 200u,
            .label = "hz.item_telem",
            .format_val = hz_fmt_telemetry,
        },
    };

    for (uint32_t i = 0u; i < 7u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) return -11;
    }

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_HZOM,
        .name          = "Hybrid Zoom HUD",
        .refresh_ms    = 200u,
        .ctx           = 0,
        .on_render     = hz_hud_render,
        .on_key        = 0,
    };
    s_hud_handle = s_ui->register_hud(&hud_spec);

    hz_register_keys();
    hz_sync_hud_vis();

    if (s_sys->trace_push) s_sys->trace_push('Z');
    S5_SYS_LOG(s_sys, "[hzoom] v2.7 ABI v3 8-BL (Persist + Video Hybrid + >4K Guard + HUD Stack + i18n) ready\n");
    return 0;
}

static const S5PluginDesc g_hzoom_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "hzoom",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = hzoom_on_register,
    .on_config_ready = hzoom_on_config_ready,
    .on_deinit       = hzoom_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_hzoom_desc;
}
