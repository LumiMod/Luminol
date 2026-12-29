/* Portrait Pose Line-Art Guide Plugin for Lumix DC-S5 (V2.90) Luminol: pose.s5p
 *
 * Inspired by ZVE10-Plugin's Portrait Pose Line-Art Guide (ZPPOS01 / .zppose):
 *   - 100% binary-compatible with ZPPOS01 (.ZPP / .ZPPOSE) 640x480 2-bit RLE bundles
 *     from ZVP-Share or tools/pack_pose_s5.py (put files in A:\POSES\ or B:\POSES\).
 *   - Built-in procedural fallback pack (4 classic portrait guides: Full / Half / Seated /
 *     Close-up) with zero .rodata bloat so the plugin works immediately without SD packs.
 *   - Hardware-accelerated DMP OpenVG 1.1 HUD overlay via ui_register_hud() (drawing rides
 *     Core's eglSwapBuffers pass; 3 narrow chained inline hooks on eglSwapBuffers, eglTerminate
 *     and eglDestroyContext only handle VGImage cleanup/epoch invalidation; 128B-aligned
 *     VG_sRGBA_8888_PRE).
 *   - Multi-angle grouping (Front -> Diag -> Side -> High -> Low -> Back), category filter,
 *     horizontal mirror, 0/90/180/270 deg rotation (auto-honoring PORTRAIT_SRC flag),
 *     4 line colors, 4 opacity steps, 1px soft dark outline toggle, 3 aspect framing modes.
 *   - 5 rebindable Live View shortcuts via S5KeySvc (Toggle / Next / Prev / Angle / Mirror).
 *   - Strict ABI v3 compliance: <1 ms on_register, deferred SD scan, 16 MiB managed heap
 *     for >=16 KiB buffers, <=1024 B stack/fn, softfp, full ZH+EN i18n, clean on_deinit.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"

#define FOURCC_POSE                 0x45534F50u /* "POSE" */

/* ZPPOS01 binary format constants (100% compatible with ZVE10-Plugin .zppose) */
#define POSE_W                      640u
#define POSE_H                      480u
#define POSE_PIXELS                 (POSE_W * POSE_H)      /* 307,200 px */
#define POSE_MASK_BYTES             (POSE_PIXELS / 4u)     /* 76,800 B (75 KiB) */
#define POSE_RGBA_BYTES             (POSE_PIXELS * 4u)     /* 1,228,800 B (1.17 MiB) */
#define POSE_HDR_BYTES              32u
#define POSE_ENTRY_BYTES            48u
#define POSE_MAX_ITEMS              128u
#define POSE_MAX_PACKS              16u
#define POSE_MAX_BUNDLE_BYTES       (512u * 1024u)         /* <=512 KiB cached in DRAM heap */
#define POSE_FLAG_PORTRAIT_SRC      (1u << 0)

/* Built-in procedural fallback poses (4 archetypes) */
#define POSE_BUILTIN_COUNT          4u

/* Verified DC-S5 V2.90 03_program OpenVG / EGL Thumb-2 entrypoints (registry/s5_v29.json) */
#define VA_EGL_TERMINATE            0x064C111Cu
#define VA_EGL_QUERY_API            0x064C2386u
#define VA_EGL_DESTROY_CONTEXT      0x064C33EEu
#define VA_EGL_SWAP_BUFFERS         0x064C3CDAu
#define VA_EGL_GET_CUR_CTX          0x064C38F6u
#define VA_EGL_GET_CUR_SURF         0x064C3952u
#define VA_EGL_GET_CUR_DPY          0x064C39DCu
#define VA_VG_GET_ERROR             0x065D9280u
#define VA_VG_FINISH                0x065D92CAu
#define VA_VG_LOAD_IDENTITY         0x065D92F2u
#define VA_VG_TRANSLATE             0x065D934Eu
#define VA_VG_SCALE                 0x065D936Au
#define VA_VG_SETI                  0x065D93D6u
#define VA_VG_DESTROY_IMAGE         0x065D9EA0u
#define VA_VG_DRAW_SUBIMG_DMP       0x065DA76Eu
#define VA_VG_CREATE_STD_IMG_DMP    0x065DA992u

/* OpenVG 1.1 / EGL 1.4 constants */
#define EGL_HEIGHT                  0x3056u
#define EGL_DRAW                    0x3059u
#define EGL_OPENVG_API              0x30A1u
#define VG_MATRIX_MODE              0x1100u
#define VG_MATRIX_PATH_U2S          0x1400u
#define VG_MATRIX_IMAGE_U2S         0x1401u
#define VG_IMAGE_QUAL_BETTER        0x0004u
#define VG_BAD_HANDLE_ERROR         0x1000u
#define VG_FMT_SRGBA_8888_PRE       0xC2u

/* Framing modes inside visible 960x640 LCD viewport */
#define POSE_FRAME_3_2              0u /* 960x640 full-frame with subtle safe margin */
#define POSE_FRAME_16_9             1u /* 960x540 centered (clears top/bottom OSD bars) */
#define POSE_FRAME_4_3              2u /* 854x640 exact 4:3 (1:1 aspect with 640x480) */

/* Categories (matching ZPPOS01) */
#define POSE_CAT_ALL                0u /* Filter: All */
#define POSE_CAT_FULL               0u /* Item cat: 0..5 */
#define POSE_CAT_HALF               1u
#define POSE_CAT_SIT                2u
#define POSE_CAT_CLOSEUP            3u
#define POSE_CAT_COUPLE             4u
#define POSE_CAT_CUSTOM             5u

/* Angles (matching ZPPOS01) */
#define POSE_ANG_NONE               0u
#define POSE_ANG_FRONT              1u
#define POSE_ANG_DIAG               2u
#define POSE_ANG_SIDE               3u
#define POSE_ANG_HIGH               4u
#define POSE_ANG_LOW                5u
#define POSE_ANG_BACK               6u

/* Colors */
#define POSE_COL_AMBER              0u
#define POSE_COL_WHITE              1u
#define POSE_COL_GREEN              2u
#define POSE_COL_CYAN               3u

/* Alpha presets */
#define POSE_ALP_25                 0u
#define POSE_ALP_40                 1u
#define POSE_ALP_60                 2u
#define POSE_ALP_85                 3u

/* Rotation presets */
#define POSE_ROT_AUTO               0u /* Auto-upright for PORTRAIT_SRC */
#define POSE_ROT_0                  1u
#define POSE_ROT_90                 2u
#define POSE_ROT_180                3u
#define POSE_ROT_270                4u

/* Key action IDs */
#define POSE_ACT_TOGGLE             1u
#define POSE_ACT_NEXT               2u
#define POSE_ACT_PREV               3u
#define POSE_ACT_ANGLE              4u
#define POSE_ACT_MIRROR             5u

/* ========================= i18n Key Table (ZH + EN 100% complete) ========================= */

static const S5TrEntry k_pose_tr[] = {
    TRANSLATION("pose.act_ang",    S5_LANG_ZH, "姿势引导: 切视角"),
    TRANSLATION("pose.act_ang",    S5_LANG_EN, "Pose: Next Angle"),
    TRANSLATION("pose.act_mir",    S5_LANG_ZH, "姿势引导: 镜像"),
    TRANSLATION("pose.act_mir",    S5_LANG_EN, "Pose: Mirror"),
    TRANSLATION("pose.act_nxt",    S5_LANG_ZH, "姿势引导: 下一个"),
    TRANSLATION("pose.act_nxt",    S5_LANG_EN, "Pose: Next"),
    TRANSLATION("pose.act_prv",    S5_LANG_ZH, "姿势引导: 上一个"),
    TRANSLATION("pose.act_prv",    S5_LANG_EN, "Pose: Prev"),
    TRANSLATION("pose.act_tgl",    S5_LANG_ZH, "姿势引导: 开关"),
    TRANSLATION("pose.act_tgl",    S5_LANG_EN, "Pose: Toggle"),
    TRANSLATION("pose.alp_25",     S5_LANG_ZH, "25% 轻透"),
    TRANSLATION("pose.alp_25",     S5_LANG_EN, "25% Light"),
    TRANSLATION("pose.alp_40",     S5_LANG_ZH, "40% 柔和"),
    TRANSLATION("pose.alp_40",     S5_LANG_EN, "40% Soft"),
    TRANSLATION("pose.alp_60",     S5_LANG_ZH, "60% 标准"),
    TRANSLATION("pose.alp_60",     S5_LANG_EN, "60% Std"),
    TRANSLATION("pose.alp_85",     S5_LANG_ZH, "85% 醒目"),
    TRANSLATION("pose.alp_85",     S5_LANG_EN, "85% Bold"),
    TRANSLATION("pose.alpha",      S5_LANG_ZH, "透明度"),
    TRANSLATION("pose.alpha",      S5_LANG_EN, "Opacity"),
    TRANSLATION("pose.ang_back",   S5_LANG_ZH, "背面"),
    TRANSLATION("pose.ang_back",   S5_LANG_EN, "Back"),
    TRANSLATION("pose.ang_diag",   S5_LANG_ZH, "斜侧"),
    TRANSLATION("pose.ang_diag",   S5_LANG_EN, "3/4"),
    TRANSLATION("pose.ang_front",  S5_LANG_ZH, "正面"),
    TRANSLATION("pose.ang_front",  S5_LANG_EN, "Front"),
    TRANSLATION("pose.ang_high",   S5_LANG_ZH, "俯视"),
    TRANSLATION("pose.ang_high",   S5_LANG_EN, "High"),
    TRANSLATION("pose.ang_low",    S5_LANG_ZH, "仰视"),
    TRANSLATION("pose.ang_low",    S5_LANG_EN, "Low"),
    TRANSLATION("pose.ang_none",   S5_LANG_ZH, "单视角"),
    TRANSLATION("pose.ang_none",   S5_LANG_EN, "Single"),
    TRANSLATION("pose.ang_side",   S5_LANG_ZH, "侧面"),
    TRANSLATION("pose.ang_side",   S5_LANG_EN, "Side"),
    TRANSLATION("pose.angle",      S5_LANG_ZH, "同套视角切换"),
    TRANSLATION("pose.angle",      S5_LANG_EN, "Switch Angle"),
    TRANSLATION("pose.badge",      S5_LANG_ZH, "角标状态栏"),
    TRANSLATION("pose.badge",      S5_LANG_EN, "Corner Badge"),
    TRANSLATION("pose.bi_0",       S5_LANG_ZH, "全身站姿"),
    TRANSLATION("pose.bi_0",       S5_LANG_EN, "Full Stand"),
    TRANSLATION("pose.bi_1",       S5_LANG_ZH, "半身侧转"),
    TRANSLATION("pose.bi_1",       S5_LANG_EN, "Half Turn"),
    TRANSLATION("pose.bi_2",       S5_LANG_ZH, "坐姿三分"),
    TRANSLATION("pose.bi_2",       S5_LANG_EN, "Seated 1/3"),
    TRANSLATION("pose.bi_3",       S5_LANG_ZH, "特写人像"),
    TRANSLATION("pose.bi_3",       S5_LANG_EN, "Close-up"),
    TRANSLATION("pose.builtin",    S5_LANG_ZH, "内置示例 (4套)"),
    TRANSLATION("pose.builtin",    S5_LANG_EN, "Built-in (4)"),
    TRANSLATION("pose.cat",        S5_LANG_ZH, "姿势分类筛选"),
    TRANSLATION("pose.cat",        S5_LANG_EN, "Category Filter"),
    TRANSLATION("pose.cat_all",    S5_LANG_ZH, "全部"),
    TRANSLATION("pose.cat_all",    S5_LANG_EN, "All"),
    TRANSLATION("pose.cat_cls",    S5_LANG_ZH, "特写"),
    TRANSLATION("pose.cat_cls",    S5_LANG_EN, "Close-up"),
    TRANSLATION("pose.cat_cpl",    S5_LANG_ZH, "双人"),
    TRANSLATION("pose.cat_cpl",    S5_LANG_EN, "Couple"),
    TRANSLATION("pose.cat_cst",    S5_LANG_ZH, "自定义"),
    TRANSLATION("pose.cat_cst",    S5_LANG_EN, "Custom"),
    TRANSLATION("pose.cat_full",   S5_LANG_ZH, "全身"),
    TRANSLATION("pose.cat_full",   S5_LANG_EN, "Full Body"),
    TRANSLATION("pose.cat_half",   S5_LANG_ZH, "半身"),
    TRANSLATION("pose.cat_half",   S5_LANG_EN, "Half Body"),
    TRANSLATION("pose.cat_sit",    S5_LANG_ZH, "坐姿"),
    TRANSLATION("pose.cat_sit",    S5_LANG_EN, "Seated"),
    TRANSLATION("pose.col_amb",    S5_LANG_ZH, "琥珀黄"),
    TRANSLATION("pose.col_amb",    S5_LANG_EN, "Amber"),
    TRANSLATION("pose.col_cyn",    S5_LANG_ZH, "青蓝"),
    TRANSLATION("pose.col_cyn",    S5_LANG_EN, "Cyan"),
    TRANSLATION("pose.col_grn",    S5_LANG_ZH, "翠绿"),
    TRANSLATION("pose.col_grn",    S5_LANG_EN, "Green"),
    TRANSLATION("pose.col_wht",    S5_LANG_ZH, "纯白"),
    TRANSLATION("pose.col_wht",    S5_LANG_EN, "White"),
    TRANSLATION("pose.color",      S5_LANG_ZH, "线稿颜色"),
    TRANSLATION("pose.color",      S5_LANG_EN, "Line Color"),
    TRANSLATION("pose.enable",     S5_LANG_ZH, "开启姿势线稿"),
    TRANSLATION("pose.enable",     S5_LANG_EN, "Enable Pose Guide"),
    TRANSLATION("pose.frame",      S5_LANG_ZH, "取景框比例"),
    TRANSLATION("pose.frame",      S5_LANG_EN, "Framing Mode"),
    TRANSLATION("pose.frm_169",    S5_LANG_ZH, "16:9 居中避让"),
    TRANSLATION("pose.frm_169",    S5_LANG_EN, "16:9 Center"),
    TRANSLATION("pose.frm_32",     S5_LANG_ZH, "3:2 全屏安全区"),
    TRANSLATION("pose.frm_32",     S5_LANG_EN, "3:2 Safe Full"),
    TRANSLATION("pose.frm_43",     S5_LANG_ZH, "4:3 原比例"),
    TRANSLATION("pose.frm_43",     S5_LANG_EN, "4:3 Native"),
    TRANSLATION("pose.info",       S5_LANG_ZH, "当前姿势信息"),
    TRANSLATION("pose.info",       S5_LANG_EN, "Active Pose Info"),
    TRANSLATION("pose.item",       S5_LANG_ZH, "当前姿势"),
    TRANSLATION("pose.item",       S5_LANG_EN, "Current Pose"),
    TRANSLATION("pose.l2_ctrl",    S5_LANG_ZH, "显示与操控"),
    TRANSLATION("pose.l2_ctrl",    S5_LANG_EN, "HUD & Keys"),
    TRANSLATION("pose.l2_main",    S5_LANG_ZH, "姿势选择"),
    TRANSLATION("pose.l2_main",    S5_LANG_EN, "Pose Select"),
    TRANSLATION("pose.l2_style",   S5_LANG_ZH, "线稿样式"),
    TRANSLATION("pose.l2_style",   S5_LANG_EN, "Line Style"),
    TRANSLATION("pose.mirror",     S5_LANG_ZH, "水平镜像翻转"),
    TRANSLATION("pose.mirror",     S5_LANG_EN, "Horizontal Mirror"),
    TRANSLATION("pose.outline",    S5_LANG_ZH, "1px 暗边轮廓"),
    TRANSLATION("pose.outline",    S5_LANG_EN, "1px Dark Outline"),
    TRANSLATION("pose.pack",       S5_LANG_ZH, "姿势包来源"),
    TRANSLATION("pose.pack",       S5_LANG_EN, "Pose Pack"),
    TRANSLATION("pose.quick",      S5_LANG_ZH, "快捷键状态"),
    TRANSLATION("pose.quick",      S5_LANG_EN, "Shortcut Hint"),
    TRANSLATION("pose.quick_v",    S5_LANG_ZH, "全局设置->按键映射可改键"),
    TRANSLATION("pose.quick_v",    S5_LANG_EN, "Bind in Global->Keys"),
    TRANSLATION("pose.rescan",     S5_LANG_ZH, "重新扫描 SD 姿势包"),
    TRANSLATION("pose.rescan",     S5_LANG_EN, "Rescan SD Packs"),
    TRANSLATION("pose.rot",        S5_LANG_ZH, "画面旋转"),
    TRANSLATION("pose.rot",        S5_LANG_EN, "Rotation"),
    TRANSLATION("pose.rot_0",      S5_LANG_ZH, "0度 横屏"),
    TRANSLATION("pose.rot_0",      S5_LANG_EN, "0 deg"),
    TRANSLATION("pose.rot_180",    S5_LANG_ZH, "180度"),
    TRANSLATION("pose.rot_180",    S5_LANG_EN, "180 deg"),
    TRANSLATION("pose.rot_270",    S5_LANG_ZH, "270度 逆时针"),
    TRANSLATION("pose.rot_270",    S5_LANG_EN, "270 deg CCW"),
    TRANSLATION("pose.rot_90",     S5_LANG_ZH, "90度 顺时针"),
    TRANSLATION("pose.rot_90",     S5_LANG_EN, "90 deg CW"),
    TRANSLATION("pose.rot_auto",   S5_LANG_ZH, "自动适配"),
    TRANSLATION("pose.rot_auto",   S5_LANG_EN, "Auto"),
    TRANSLATION("pose.t_mir_off",  S5_LANG_ZH, "姿势镜像: 关"),
    TRANSLATION("pose.t_mir_off",  S5_LANG_EN, "Pose Mirror: OFF"),
    TRANSLATION("pose.t_mir_on",   S5_LANG_ZH, "姿势镜像: 开"),
    TRANSLATION("pose.t_mir_on",   S5_LANG_EN, "Pose Mirror: ON"),
    TRANSLATION("pose.t_no_ang",   S5_LANG_ZH, "当前姿势仅单视角"),
    TRANSLATION("pose.t_no_ang",   S5_LANG_EN, "Single-angle pose"),
    TRANSLATION("pose.t_off",      S5_LANG_ZH, "姿势引导已关闭"),
    TRANSLATION("pose.t_off",      S5_LANG_EN, "Pose Guide OFF"),
    TRANSLATION("pose.t_on",       S5_LANG_ZH, "姿势引导已开启"),
    TRANSLATION("pose.t_on",       S5_LANG_EN, "Pose Guide ON"),
    TRANSLATION("pose.t_pack_err", S5_LANG_ZH, "姿势包错误，已回退内置"),
    TRANSLATION("pose.t_pack_err", S5_LANG_EN, "Bad pose pack, using built-in"),
    TRANSLATION("pose.t_scan_ok",  S5_LANG_ZH, "SD 姿势包扫描完成"),
    TRANSLATION("pose.t_scan_ok",  S5_LANG_EN, "SD Pose Packs Scanned"),
    TRANSLATION("pose.tab",        S5_LANG_ZH, "姿势引导"),
    TRANSLATION("pose.tab",        S5_LANG_EN, "Pose Guide"),
};

/* ========================= Static Data Structures ========================= */

typedef struct {
    char    path[32];  /* e.g. "A:\\POSES\\PACK01.ZPP" */
    char    label[16]; /* Short display name */
} PosePackSlot;

typedef struct {
    char     name[32];
    char     group[32];  /* Must fit full 31-byte name prefix so long stems never collide */
    uint8_t  category;
    uint8_t  flags;
    uint8_t  angle;
    uint8_t  group_id;
    uint32_t data_offset;
    uint32_t data_len;
    uint32_t data_crc32;
} PoseEntryMeta;

/* Service pointers */
static const S5SysSvc   *s_sys   = 0;
static const S5SchedSvc *s_sched = 0;
static const S5HookSvc  *s_hook  = 0;
static const S5HeapSvc  *s_heap  = 0;
static const S5FsSvc    *s_fs    = 0;
static const S5KvSvc    *s_kv    = 0;
static const S5UiSvc    *s_ui    = 0;
static const S5KeySvc   *s_key   = 0;

typedef uint32_t (*egl_term_fn)(uint32_t dpy);
typedef uint32_t (*egl_dctx_fn)(uint32_t dpy, uint32_t ctx);
typedef uint32_t (*egl_swap_fn)(uint32_t dpy, uint32_t surf);

static S5KvHandle        s_kv_h          = S5_KV_INVALID_HANDLE;
static S5UiHandle        s_hud_h         = S5_UI_INVALID_HANDLE;
static S5SchedHandle     s_timer_h       = S5_SCHED_INVALID_HANDLE;
static S5HookId          s_hk_egl_term   = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_egl_dctx   = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_egl_swap   = S5_HOOK_INVALID_ID;
static egl_term_fn       s_next_egl_term = 0;
static egl_dctx_fn       s_next_egl_dctx = 0;
static egl_swap_fn       s_next_egl_swap = 0;
static S5KeyHandle       s_act_h[5]      = { -1, -1, -1, -1, -1 };

/* Persisted user config */
static int32_t           s_enabled    = 0;
static int32_t           s_pack_idx   = 0; /* 0 = Built-in, 1..s_pack_cnt = SD packs */
static int32_t           s_cat_filter = 0; /* 0 = All, 1..6 = cat+1 */
static int32_t           s_pose_idx   = 0; /* Index inside filtered list */
static int32_t           s_color      = (int32_t)POSE_COL_AMBER;
static int32_t           s_alpha      = (int32_t)POSE_ALP_60;
static int32_t           s_outline    = 1;
static int32_t           s_mirror     = 0;
static int32_t           s_rot_mode   = (int32_t)POSE_ROT_AUTO;
static int32_t           s_frame_mode = (int32_t)POSE_FRAME_3_2;
static int32_t           s_show_badge = 1;

/* Runtime state */
static volatile uint8_t  s_boot_ready  = 0u; /* Set after on_config_ready: prevents KV replay SD I/O */
static volatile uint8_t  s_deinited    = 0u;
static volatile uint8_t  s_hud_vis_cur = 0u;
static volatile uint8_t  s_img_dirty   = 1u;
static volatile uint8_t  s_mask_ready  = 0u;
static volatile uint8_t  s_async_state = 0u; /* 0=idle, 1=scan, 2=load_pack, 3=decode (monotonic min) */
static volatile uint8_t  s_job_queued  = 0u; /* At most 1 post_deferred job in flight in Core s_jobs */
static volatile uint8_t  s_want_rescan = 0u;
static volatile uint8_t  s_want_free_idle = 0u; /* Release heap & VGImage cleanly when user disables */
static volatile uint32_t s_egl_epoch   = 0u; /* Incremented on eglTerminate / eglDestroyContext */
static volatile uint32_t s_dpy_epoch   = 0u; /* Incremented ONLY on eglTerminate (whole display) */
static volatile uint32_t s_in_flight   = 0u; /* Active render/job/hook/timer/key counter for unload safety */
static volatile uint32_t s_buf_gate    = 0u; /* Bit31=freeing, low bits=active heap-buffer users */
static volatile uint32_t s_mask_seq    = 0u; /* Even=stable, odd=s_mask_buf being decoded */
static uint8_t           s_cur_flags   = 0u;

/* SD pack catalog & active bundle metadata (small .bss: ~12 KiB total) */
static PosePackSlot      s_packs[POSE_MAX_PACKS];
static char              s_pack_alias[POSE_MAX_PACKS][24]; /* Optional UTF-8 display names from NAMES.TXT */
static uint8_t           s_names_io_buf[4096] __attribute__((aligned(64))); /* 64B DMA-aligned NAMES.TXT scratch */
static uint32_t          s_pack_cnt   = 0u;
static PoseEntryMeta     s_items[POSE_MAX_ITEMS];
static uint32_t          s_item_cnt   = 0u;
static uint16_t          s_filt_idx[POSE_MAX_ITEMS];
static uint32_t          s_filt_cnt   = 0u;
static int32_t           s_loaded_pack = -1;
static int32_t           s_meta_pack   = 0;  /* Pack index whose metadata resides in s_items[] */

/* Large buffers (>= 16 KiB) strictly allocated on Core 16 MiB managed DRAM heap */
static uint8_t          *s_bundle_buf  = 0; /* Cached .ZPP bytes (<= 512 KiB) */
static uint32_t          s_bundle_len  = 0u;
static uint8_t          *s_mask_buf    = 0; /* Decoded 640x480 2-bit mask (76,800 B) */
static uint32_t         *s_rgba_buf    = 0; /* 128B-aligned VG_sRGBA_8888_PRE (1,228,800 B) */

/* OpenVG image handle bound strictly to (s_vg_dpy, s_vg_ctx, s_vg_epoch) */
static volatile uint32_t s_vg_img      = 0u;
static volatile uint32_t s_vg_dpy      = 0u;
static volatile uint32_t s_vg_ctx      = 0u;
static volatile uint32_t s_vg_epoch    = 0u;

/* Deferred retirement queue for VGImages left behind on another still-alive OpenVG context:
 * prevents handle leaks across live context switches while obeying single-context VG ownership. */
#define POSE_MAX_RETIRE         4u
typedef struct {
    uint32_t img;
    uint32_t dpy;
    uint32_t ctx;
    uint32_t epoch;
} PoseRetireSlot;
static PoseRetireSlot    s_retire[POSE_MAX_RETIRE];
static volatile uint32_t s_retire_cnt  = 0u;

#define POSE_GATE_FREEING       0x80000000u

static int pose_buf_try_acquire(void) {
    for (;;) {
        uint32_t cur = __atomic_load_n(&s_buf_gate, __ATOMIC_ACQUIRE);
        if (cur & POSE_GATE_FREEING) return 0;
        if (__atomic_compare_exchange_n(&s_buf_gate, &cur, cur + 1u, 1,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 1;
        }
    }
}

static void pose_buf_release(void) {
    (void)__atomic_sub_fetch(&s_buf_gate, 1u, __ATOMIC_RELEASE);
}

/* ========================= Minimal Static Helpers (0 external symbols) ========================= */

static uint32_t p_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static void p_strcpy_n(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    uint32_t i = 0u;
    if (src) {
        while (i + 1u < cap && src[i]) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

/* Strict Unicode scalar UTF-8 boundary-safe copy: rejects overlong encodings, UTF-16 surrogates
 * (U+D800..U+DFFF), code points > U+10FFFF, BOM/noncharacters, ASCII control chars, and invalid
 * continuation bytes (e.g. GBK/ANSI) so nothing outside clean text reaches the OEM font engine.
 * Returns 1 on non-empty valid UTF-8, 0 if invalid or empty (never leaves partial mojibake). */
/* Validate a single Unicode scalar character within [s, s+avail). Returns its UTF-8 byte
 * length (1..4) on success, or 0 on invalid/unsupported sequence or any control/format char. */
static uint32_t utf8_valid_char_len(const uint8_t *s, uint32_t avail) {
    if (!s || avail == 0u) return 0u;
    uint8_t b = s[0];
    if (b < 0x80u) {
        if (b < 0x20u || b == 0x7Fu) return 0u; /* ASCII control char */
        return 1u;
    }
    uint32_t seq = 1u;
    if (b >= 0xC2u && b <= 0xDFu) seq = 2u;
    else if (b >= 0xE0u && b <= 0xEFu) seq = 3u;
    else if (b >= 0xF0u && b <= 0xF4u) seq = 4u;
    else return 0u; /* stray continuation, overlong 0xC0/0xC1, or > U+10FFFF lead (>0xF4) */
    if (avail < seq) return 0u;
    for (uint32_t k = 1u; k < seq; ++k) {
        if ((s[k] & 0xC0u) != 0x80u) return 0u; /* bad continuation byte */
    }
    if (seq == 2u) {
        if (b == 0xC2u && s[1] < 0xA0u) return 0u; /* C1 controls U+0080..U+009F (NEL, CSI) */
    } else if (seq == 3u) {
        uint8_t c1 = s[1], c2 = s[2];
        if ((b == 0xE0u && c1 < 0xA0u) ||               /* overlong 3-byte */
            (b == 0xEDu && c1 > 0x9Fu) ||               /* surrogate U+D800..U+DFFF */
            (b == 0xEFu && ((c1 == 0xBBu && c2 == 0xBFu) ||    /* BOM U+FEFF */
                            (c1 == 0xBFu && c2 >= 0xBEu)))) { /* noncharacters U+FFFE/U+FFFF */
            return 0u;
        }
        if (b == 0xE2u && c1 == 0x80u && c2 >= 0xA8u && c2 <= 0xAEu) return 0u; /* U+2028..U+202E line/bidi */
        if (b == 0xE2u && c1 == 0x81u && c2 >= 0xA6u && c2 <= 0xA9u) return 0u; /* U+2066..U+2069 bidi isolate */
    } else if (seq == 4u) {
        uint8_t c1 = s[1];
        if ((b == 0xF0u && c1 < 0x90u) || (b == 0xF4u && c1 > 0x8Fu)) return 0u; /* overlong / > U+10FFFF */
    }
    return seq;
}

static int p_strcpy_utf8_n(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0u) return 0;
    uint32_t o = 0u; /* output byte count */
    uint32_t i = 0u; /* input byte offset */
    int trunc = 0;
    if (src) {
        while (src[i]) {
            uint32_t seq = utf8_valid_char_len((const uint8_t *)(src + i), p_strlen(src + i));
            if (seq == 0u) {
                dst[0] = '\0';
                return 0; /* reject whole string on any invalid byte/control/format char, even past cap */
            }
            if (!trunc && o + seq < cap) { /* copy only complete chars that fit before cap - 1 */
                for (uint32_t k = 0u; k < seq; ++k) dst[o + k] = src[i + k];
                o += seq;
            } else {
                trunc = 1; /* latch on first non-fitting char: keep validating tail, never append past it */
            }
            i += seq; /* keep validating the remaining tail after cap is reached */
        }
    }
    dst[o] = '\0';
    return (o > 0u) ? 1 : 0;
}

/* Sanitize an untrusted .ZPP table entry name (fixed field up to max_bytes, not necessarily
 * NUL-terminated): keep valid UTF-8 text within cap, drop invalid/control bytes (e.g. GBK or
 * a multi-byte char cut by the 31-byte field limit) byte-by-byte, never emit partial UTF-8. */
static void p_sanitize_utf8_entry(char *dst, uint32_t cap, const char *src, uint32_t max_bytes) {
    if (!dst || cap == 0u) return;
    uint32_t o = 0u;
    uint32_t k = 0u;
    while (k < max_bytes && src[k] != '\0') {
        uint32_t seq = utf8_valid_char_len((const uint8_t *)(src + k), max_bytes - k);
        if (seq == 0u) {
            k++; /* skip offending byte (e.g. GBK byte or dangling lead of truncated char) */
            continue;
        }
        if (o + seq >= cap) break;
        for (uint32_t j = 0u; j < seq; ++j) dst[o + j] = src[k + j];
        o += seq;
        k += seq;
    }
    if (o == 0u) dst[o++] = '?'; /* fallback non-empty label so menu row never looks broken */
    dst[o] = '\0';
}

static void p_strcat_n(char *dst, uint32_t cap, const char *src) {
    if (!dst || !src || cap == 0u) return;
    uint32_t n = p_strlen(dst);
    uint32_t i = 0u;
    while (n + 1u < cap && src[i]) {
        dst[n++] = src[i++];
    }
    dst[n] = '\0';
}

static void p_append_u32(char *dst, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t len = 0u;
    if (v == 0u) {
        tmp[len++] = '0';
    } else {
        while (v > 0u && len < 11u) {
            tmp[len++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    uint32_t n = p_strlen(dst);
    while (len > 0u && n + 1u < cap) {
        dst[n++] = tmp[--len];
    }
    dst[n] = '\0';
}

static char p_tolower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int p_str_ieq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (p_tolower(*a) != p_tolower(*b)) return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static int p_strcmp_ci(const char *a, const char *b) {
    if (!a || !b) return (!a && !b) ? 0 : (!a ? -1 : 1);
    while (*a && *b) {
        char ca = p_tolower(*a), cb = p_tolower(*b);
        if (ca != cb) return (ca < cb) ? -1 : 1;
        a++;
        b++;
    }
    if (*a) return 1;
    if (*b) return -1;
    return 0;
}

static int p_str_ends_ci(const char *s, const char *suf) {
    uint32_t sl = p_strlen(s);
    uint32_t fl = p_strlen(suf);
    if (fl == 0u || sl < fl) return 0;
    return p_str_ieq(s + sl - fl, suf);
}

static void p_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) p[i] = v;
}

static void p_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; ++i) d[i] = s[i];
}

static uint16_t p_rd_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t p_rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t p_crc32(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint32_t p_f32_bits(float v) {
    union { float f; uint32_t u; } x;
    x.f = v;
    return x.u;
}

/* ========================= Verified 03_program OpenVG/EGL Wrappers ========================= */

static uint32_t fw_egl_query_api(void) {
    uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)(VA_EGL_QUERY_API | 1u);
    return fn();
}

static uint32_t fw_egl_get_cur_ctx(void) {
    uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)(VA_EGL_GET_CUR_CTX | 1u);
    return fn();
}

static uint32_t fw_egl_get_cur_surf(uint32_t readdraw) {
    uint32_t (*fn)(uint32_t) = (uint32_t (*)(uint32_t))(uintptr_t)(VA_EGL_GET_CUR_SURF | 1u);
    return fn(readdraw);
}

static uint32_t fw_egl_get_cur_dpy(void) {
    uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)(VA_EGL_GET_CUR_DPY | 1u);
    return fn();
}

static uint32_t fw_vg_get_error(void) {
    uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)(VA_VG_GET_ERROR | 1u);
    return fn();
}

static void fw_vg_finish(void) {
    void (*fn)(void) = (void (*)(void))(uintptr_t)(VA_VG_FINISH | 1u);
    fn();
}

static void fw_vg_load_identity(void) {
    void (*fn)(void) = (void (*)(void))(uintptr_t)(VA_VG_LOAD_IDENTITY | 1u);
    fn();
}

static void fw_vg_translate(float tx, float ty) {
    void (*fn)(uint32_t, uint32_t) = (void (*)(uint32_t, uint32_t))(uintptr_t)(VA_VG_TRANSLATE | 1u);
    fn(p_f32_bits(tx), p_f32_bits(ty));
}

static void fw_vg_scale(float sx, float sy) {
    void (*fn)(uint32_t, uint32_t) = (void (*)(uint32_t, uint32_t))(uintptr_t)(VA_VG_SCALE | 1u);
    fn(p_f32_bits(sx), p_f32_bits(sy));
}

static void fw_vg_seti(uint32_t param, int32_t val) {
    void (*fn)(uint32_t, int32_t) = (void (*)(uint32_t, int32_t))(uintptr_t)(VA_VG_SETI | 1u);
    fn(param, val);
}

static void fw_vg_destroy_image(uint32_t img) {
    void (*fn)(uint32_t) = (void (*)(uint32_t))(uintptr_t)(VA_VG_DESTROY_IMAGE | 1u);
    fn(img);
}

static uint32_t fw_vg_create_std_img(uint32_t fmt, int32_t w, int32_t h,
                                     uint32_t bytes, const void *data, uint32_t qual) {
    uint32_t (*fn)(uint32_t, int32_t, int32_t, uint32_t, const void *, uint32_t) =
        (uint32_t (*)(uint32_t, int32_t, int32_t, uint32_t, const void *, uint32_t))(uintptr_t)(VA_VG_CREATE_STD_IMG_DMP | 1u);
    return fn(fmt, w, h, bytes, data, qual);
}

static void fw_vg_draw_subimg(uint32_t img, int32_t x, int32_t y, int32_t w, int32_t h) {
    void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t) =
        (void (*)(uint32_t, int32_t, int32_t, int32_t, int32_t))(uintptr_t)(VA_VG_DRAW_SUBIMG_DMP | 1u);
    fn(img, x, y, w, h);
}

/* ========================= Built-in Procedural 2-bit Pose Line-Art ========================= */

static void mask_set_px(uint8_t *m, int32_t x, int32_t y, uint8_t val) {
    if (x < 0 || x >= (int32_t)POSE_W || y < 0 || y >= (int32_t)POSE_H) return;
    uint32_t idx = (uint32_t)y * POSE_W + (uint32_t)x;
    uint32_t byte_i = idx >> 2;
    uint32_t shift  = (idx & 3u) * 2u;
    uint8_t cur = (uint8_t)((m[byte_i] >> shift) & 3u);
    /* Preserve main contour (2) over fine line (3) and outline (1) */
    if (cur == 2u && val != 2u) return;
    if (cur == 3u && val == 1u) return;
    m[byte_i] = (uint8_t)((m[byte_i] & ~(3u << shift)) | ((val & 3u) << shift));
}

static uint8_t mask_get_px(const uint8_t *m, int32_t x, int32_t y) {
    if (x < 0 || x >= (int32_t)POSE_W || y < 0 || y >= (int32_t)POSE_H) return 0u;
    uint32_t idx = (uint32_t)y * POSE_W + (uint32_t)x;
    return (uint8_t)((m[idx >> 2] >> ((idx & 3u) * 2u)) & 3u);
}

static void mask_draw_dot(uint8_t *m, int32_t cx, int32_t cy, int32_t r, uint8_t val) {
    for (int32_t dy = -r; dy <= r; ++dy) {
        for (int32_t dx = -r; dx <= r; ++dx) {
            if (dx * dx + dy * dy <= r * r)
                mask_set_px(m, cx + dx, cy + dy, val);
        }
    }
}

static void mask_draw_line(uint8_t *m, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                           int32_t thick, uint8_t val) {
    int32_t dx = x1 - x0;
    int32_t dy = y1 - y0;
    int32_t ax = (dx < 0) ? -dx : dx;
    int32_t ay = (dy < 0) ? -dy : dy;
    int32_t steps = (ax > ay) ? ax : ay;
    if (steps <= 0) {
        mask_draw_dot(m, x0, y0, thick, val);
        return;
    }
    for (int32_t i = 0; i <= steps; ++i) {
        int32_t x = x0 + (dx * i) / steps;
        int32_t y = y0 + (dy * i) / steps;
        mask_draw_dot(m, x, y, thick, val);
    }
}

static void mask_draw_ellipse(uint8_t *m, int32_t cx, int32_t cy, int32_t rx, int32_t ry,
                              int32_t thick, uint8_t val) {
    /* 48-segment integer ellipse using simple octant-free step approximation */
    static const int8_t k_cos[16] = {
        100, 92, 71, 38, 0, -38, -71, -92, -100, -92, -71, -38, 0, 38, 71, 92
    };
    static const int8_t k_sin[16] = {
        0, 38, 71, 92, 100, 92, 71, 38, 0, -38, -71, -92, -100, -92, -71, -38
    };
    for (int32_t i = 0; i < 16; ++i) {
        int32_t j = (i + 1) & 15;
        int32_t x0 = cx + (rx * (int32_t)k_cos[i]) / 100;
        int32_t y0 = cy + (ry * (int32_t)k_sin[i]) / 100;
        int32_t x1 = cx + (rx * (int32_t)k_cos[j]) / 100;
        int32_t y1 = cy + (ry * (int32_t)k_sin[j]) / 100;
        mask_draw_line(m, x0, y0, x1, y1, thick, val);
    }
}

static void mask_add_outline(uint8_t *m) {
    for (int32_t y = 1; y < (int32_t)POSE_H - 1; ++y) {
        for (int32_t x = 1; x < (int32_t)POSE_W - 1; ++x) {
            if (mask_get_px(m, x, y) != 0u) continue;
            if (mask_get_px(m, x - 1, y) == 2u || mask_get_px(m, x + 1, y) == 2u ||
                mask_get_px(m, x, y - 1) == 2u || mask_get_px(m, x, y + 1) == 2u) {
                mask_set_px(m, x, y, 1u);
            }
        }
    }
}

/* Generate 4 clean procedural portrait framing guides (Full / Half / Seated / Close-up) */
static void generate_builtin_pose(uint32_t idx, uint8_t *m) {
    p_memset(m, 0u, POSE_MASK_BYTES);
    /* Subtle eye-line & rule-of-thirds reference marks (val=3 fine structure) */
    if (idx == 0u) {
        /* 0: Full-body S-curve standing pose */
        mask_draw_ellipse(m, 320, 78, 22, 28, 2, 2u); /* Head */
        mask_draw_line(m, 312, 106, 308, 122, 1, 2u); /* Neck L */
        mask_draw_line(m, 328, 106, 332, 122, 1, 2u); /* Neck R */
        mask_draw_line(m, 272, 134, 368, 126, 2, 2u); /* Tilted shoulders */
        mask_draw_line(m, 272, 134, 288, 236, 2, 2u); /* Torso L */
        mask_draw_line(m, 368, 126, 356, 232, 2, 2u); /* Torso R */
        mask_draw_line(m, 288, 236, 356, 232, 1, 3u); /* Waistline */
        mask_draw_line(m, 272, 134, 246, 198, 2, 2u); /* Left arm on hip */
        mask_draw_line(m, 246, 198, 286, 238, 2, 2u);
        mask_draw_line(m, 368, 126, 386, 212, 2, 2u); /* Right arm relaxed */
        mask_draw_line(m, 386, 212, 378, 286, 2, 2u);
        mask_draw_line(m, 288, 236, 276, 344, 2, 2u); /* Left leg weight */
        mask_draw_line(m, 276, 344, 286, 444, 2, 2u);
        mask_draw_line(m, 356, 232, 368, 338, 2, 2u); /* Right leg stepped forward */
        mask_draw_line(m, 368, 338, 346, 448, 2, 2u);
        mask_draw_line(m, 320, 128, 322, 234, 0, 3u); /* Center spine axis */
    } else if (idx == 1u) {
        /* 1: Half-body 3/4 turn portrait */
        mask_draw_ellipse(m, 332, 132, 42, 54, 2, 2u); /* Head */
        mask_draw_line(m, 314, 186, 310, 216, 2, 2u);  /* Neck L */
        mask_draw_line(m, 348, 186, 354, 216, 2, 2u);  /* Neck R */
        mask_draw_line(m, 224, 246, 310, 216, 2, 2u);  /* Far shoulder */
        mask_draw_line(m, 354, 216, 434, 260, 2, 2u);  /* Near shoulder */
        mask_draw_line(m, 224, 246, 196, 380, 2, 2u);  /* Far arm */
        mask_draw_line(m, 196, 380, 250, 466, 2, 2u);
        mask_draw_line(m, 434, 260, 458, 392, 2, 2u);  /* Near arm */
        mask_draw_line(m, 458, 392, 410, 466, 2, 2u);
        mask_draw_line(m, 254, 270, 264, 466, 1, 3u);  /* Torso inner L */
        mask_draw_line(m, 398, 282, 382, 466, 1, 3u);  /* Torso inner R */
        mask_draw_line(m, 290, 132, 374, 132, 0, 3u);  /* Eye line */
        mask_draw_line(m, 326, 90,  326, 178, 0, 3u);  /* Face center */
    } else if (idx == 2u) {
        /* 2: Seated rule-of-thirds pose */
        mask_draw_ellipse(m, 232, 118, 34, 44, 2, 2u); /* Head on left third */
        mask_draw_line(m, 220, 162, 218, 184, 2, 2u);
        mask_draw_line(m, 244, 162, 248, 184, 2, 2u);
        mask_draw_line(m, 174, 206, 292, 196, 2, 2u);  /* Shoulders */
        mask_draw_line(m, 174, 206, 186, 326, 2, 2u);  /* Back/torso */
        mask_draw_line(m, 292, 196, 284, 316, 2, 2u);
        mask_draw_line(m, 292, 196, 342, 282, 2, 2u);  /* Arm resting on knee */
        mask_draw_line(m, 342, 282, 372, 304, 2, 2u);
        mask_draw_line(m, 186, 326, 392, 314, 2, 2u);  /* Thighs horizontal */
        mask_draw_line(m, 392, 314, 424, 448, 2, 2u);  /* Lower leg diagonal */
        mask_draw_line(m, 356, 324, 380, 448, 1, 3u);  /* Second leg */
        mask_draw_line(m, 140, 344, 460, 344, 0, 3u);  /* Bench horizon line */
    } else {
        /* 3: Close-up headshot (upper-third eye alignment) */
        mask_draw_ellipse(m, 320, 186, 78, 102, 2, 2u); /* Head oval */
        mask_draw_line(m, 274, 284, 266, 342, 2, 2u);   /* Neck L */
        mask_draw_line(m, 366, 284, 374, 342, 2, 2u);   /* Neck R */
        mask_draw_line(m, 128, 412, 266, 342, 2, 2u);   /* Shoulder L */
        mask_draw_line(m, 374, 342, 512, 412, 2, 2u);   /* Shoulder R */
        mask_draw_line(m, 128, 412, 114, 474, 2, 2u);
        mask_draw_line(m, 512, 412, 526, 474, 2, 2u);
        /* Fine facial guide lines (val=3) */
        mask_draw_line(m, 246, 174, 394, 174, 0, 3u);   /* Eye line */
        mask_draw_line(m, 320, 92,  320, 282, 0, 3u);   /* Nose bridge */
        mask_draw_line(m, 288, 236, 352, 236, 0, 3u);   /* Mouth line */
    }
    mask_add_outline(m);
}

/* ========================= ZPPOS01 Parser & RLE Decoder ========================= */

static uint8_t parse_group_and_angle(const char *raw_name, char *out_group, uint32_t cap) {
    static const struct { const char *suf; uint8_t ang; } k_sufs[] = {
        { "_three_quarter", POSE_ANG_DIAG  }, { "-three_quarter", POSE_ANG_DIAG  },
        { "_profile",       POSE_ANG_SIDE  }, { "-profile",       POSE_ANG_SIDE  },
        { "_bottom",        POSE_ANG_LOW   }, { "-bottom",        POSE_ANG_LOW   },
        { "_front",         POSE_ANG_FRONT }, { "-front",         POSE_ANG_FRONT },
        { "_above",         POSE_ANG_HIGH  }, { "-above",         POSE_ANG_HIGH  },
        { "_below",         POSE_ANG_LOW   }, { "-below",         POSE_ANG_LOW   },
        { "_diag",          POSE_ANG_DIAG  }, { "-diag",          POSE_ANG_DIAG  },
        { "_side",          POSE_ANG_SIDE  }, { "-side",          POSE_ANG_SIDE  },
        { "_high",          POSE_ANG_HIGH  }, { "-high",          POSE_ANG_HIGH  },
        { "_back",          POSE_ANG_BACK  }, { "-back",          POSE_ANG_BACK  },
        { "_rear",          POSE_ANG_BACK  }, { "-rear",          POSE_ANG_BACK  },
        { "_low",           POSE_ANG_LOW   }, { "-low",           POSE_ANG_LOW   },
        { "_top",           POSE_ANG_HIGH  }, { "-top",           POSE_ANG_HIGH  },
        { "_3q",            POSE_ANG_DIAG  }, { "-3q",            POSE_ANG_DIAG  },
    };
    uint32_t n = p_strlen(raw_name);
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_sufs) / sizeof(k_sufs[0])); ++i) {
        if (p_str_ends_ci(raw_name, k_sufs[i].suf)) {
            uint32_t fl = p_strlen(k_sufs[i].suf);
            if (n > fl) {
                uint32_t gl = n - fl;
                p_sanitize_utf8_entry(out_group, cap, raw_name, gl);
                return k_sufs[i].ang;
            }
        }
    }
    p_sanitize_utf8_entry(out_group, cap, raw_name, p_strlen(raw_name));
    return POSE_ANG_NONE;
}

static int zppos_rle_decode(const uint8_t *src, uint32_t src_len, uint8_t *dst75k) {
    uint32_t pos = 0u;
    uint32_t out = 0u;
    while (pos < src_len) {
        uint8_t tag = src[pos++];
        uint8_t op  = (uint8_t)((tag >> 6) & 3u);
        uint32_t arg = (uint32_t)(tag & 0x3Fu);
        if (op == 0u) {
            uint32_t run = arg + 1u;
            if (run > (POSE_MASK_BYTES - out)) return -1;
            p_memset(dst75k + out, 0u, run);
            out += run;
        } else if (op == 1u) {
            if (pos >= src_len) return -1;
            uint32_t lo = (uint32_t)src[pos++];
            uint32_t run = ((arg << 8) | lo) + 1u;
            if (run > (POSE_MASK_BYTES - out)) return -1;
            p_memset(dst75k + out, 0u, run);
            out += run;
        } else if (op == 2u) {
            if (pos >= src_len) return -1;
            uint8_t val = src[pos++];
            uint32_t run = arg + 2u;
            if (run > (POSE_MASK_BYTES - out)) return -1;
            p_memset(dst75k + out, val, run);
            out += run;
        } else {
            uint32_t run = arg + 1u;
            if (run > (src_len - pos) || run > (POSE_MASK_BYTES - out)) return -1;
            for (uint32_t i = 0u; i < run; ++i) dst75k[out + i] = src[pos + i];
            pos += run;
            out += run;
        }
    }
    return (out == POSE_MASK_BYTES) ? 0 : -1;
}

static void assign_item_groups(void) {
    uint8_t next_gid = 0u;
    for (uint32_t i = 0u; i < s_item_cnt; ++i) {
        int found = -1;
        for (uint32_t j = 0u; j < i; ++j) {
            if (p_str_ieq(s_items[i].group, s_items[j].group)) {
                found = (int)s_items[j].group_id;
                break;
            }
        }
        if (found >= 0) {
            s_items[i].group_id = (uint8_t)found;
        } else {
            s_items[i].group_id = next_gid++;
        }
    }
}

static int cat_has_items(int32_t cat_filter) {
    if (cat_filter <= 0 || s_item_cnt == 0u) return 1;
    for (uint32_t i = 0u; i < s_item_cnt; ++i) {
        if ((int32_t)s_items[i].category == (cat_filter - 1)) return 1;
    }
    return 0;
}

static void kv_persist_ui_item(uint16_t item_id, int32_t val);
static void mark_ui_dirty(void);

static void rebuild_filtered_list(void) {
    s_filt_cnt = 0u;
    for (uint32_t i = 0u; i < s_item_cnt; ++i) {
        if (s_cat_filter == 0 || (int32_t)s_items[i].category == (s_cat_filter - 1)) {
            s_filt_idx[s_filt_cnt++] = (uint16_t)i;
        }
    }
    if (s_filt_cnt == 0u && s_item_cnt > 0u) {
        if (s_cat_filter != 0) {
            s_cat_filter = 0;
            if (s_boot_ready) kv_persist_ui_item(3u, 0);
        }
        for (uint32_t i = 0u; i < s_item_cnt; ++i) s_filt_idx[s_filt_cnt++] = (uint16_t)i;
    }
    if (s_pose_idx < 0 || (uint32_t)s_pose_idx >= s_filt_cnt) {
        s_pose_idx = 0;
        if (s_boot_ready) kv_persist_ui_item(4u, 0);
    }
}

static void load_builtin_catalog(void) {
    static const char *const k_bi_names[POSE_BUILTIN_COUNT] = {
        "bi_full_front", "bi_half_diag", "bi_sit_diag", "bi_close_front"
    };
    static const uint8_t k_bi_cats[POSE_BUILTIN_COUNT] = {
        POSE_CAT_FULL, POSE_CAT_HALF, POSE_CAT_SIT, POSE_CAT_CLOSEUP
    };
    static const uint8_t k_bi_angs[POSE_BUILTIN_COUNT] = {
        POSE_ANG_FRONT, POSE_ANG_DIAG, POSE_ANG_DIAG, POSE_ANG_FRONT
    };

    if (s_bundle_buf && s_heap && s_heap->free) {
        s_heap->free(s_bundle_buf);
        s_bundle_buf = 0;
        s_bundle_len = 0u;
    }
    s_item_cnt = POSE_BUILTIN_COUNT;
    for (uint32_t i = 0u; i < POSE_BUILTIN_COUNT; ++i) {
        p_strcpy_n(s_items[i].name, sizeof(s_items[i].name), k_bi_names[i]);
        (void)parse_group_and_angle(s_items[i].name, s_items[i].group, sizeof(s_items[i].group));
        s_items[i].category    = k_bi_cats[i];
        s_items[i].flags       = 0u;
        s_items[i].angle       = k_bi_angs[i];
        s_items[i].data_offset = 0u;
        s_items[i].data_len    = 0u;
        s_items[i].data_crc32  = 0u;
    }
    assign_item_groups();
    s_loaded_pack = 0;
    s_meta_pack   = 0;
    rebuild_filtered_list();
}

/* Revert cleanly to built-in after an SD pack failure: keep s_pack_idx in sync with
 * s_loaded_pack==0 AND update KV (_ui.2/_ui.4) so UI labels, HUD pixels, and subsequent
 * reboots never disagree or repeatedly re-read a broken SD file. */
static int revert_to_builtin_on_error(int code) {
    s_pack_idx    = 0;
    s_pose_idx    = 0;
    s_mask_ready  = 0u;
    kv_persist_ui_item(2u, 0);
    kv_persist_ui_item(4u, 0);
    mark_ui_dirty();
    load_builtin_catalog();
    if (s_ui && s_ui->toast && !s_deinited) {
        s_ui->toast("pose.t_pack_err", 1500u);
    }
    return code;
}

static int load_sd_pack(int32_t pack_idx) {
    if (pack_idx <= 0 || (uint32_t)(pack_idx - 1) >= s_pack_cnt) {
        int was_oob = (pack_idx > 0) ? 1 : 0;
        s_pack_idx = 0;
        if (was_oob) {
            /* Out-of-range SD index reverted to Built-in: keep KV _ui.2 in sync immediately */
            kv_persist_ui_item(2u, 0);
            mark_ui_dirty();
        }
        load_builtin_catalog();
        return 0;
    }
    if (!s_fs || !s_heap || !s_fs->read_all) {
        return revert_to_builtin_on_error(-1);
    }
    const char *path = s_packs[pack_idx - 1].path;
    if (!s_bundle_buf) {
        s_bundle_buf = (uint8_t *)s_heap->alloc(POSE_MAX_BUNDLE_BYTES, 64u);
        if (!s_bundle_buf) {
            return revert_to_builtin_on_error(-1);
        }
    }
    uint32_t nread = 0u;
    if (s_fs->read_all(path, s_bundle_buf, POSE_MAX_BUNDLE_BYTES, &nread) != 0 ||
        nread < POSE_HDR_BYTES) {
        return revert_to_builtin_on_error(-2);
    }
    /* Verify ZPPOS01 magic + header fields + header CRC32 */
    static const uint8_t k_magic[8] = { 'Z', 'P', 'P', 'O', 'S', '0', '1', 0u };
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (s_bundle_buf[i] != k_magic[i]) {
            return revert_to_builtin_on_error(-3);
        }
    }
    uint32_t ver   = p_rd_u32_le(s_bundle_buf + 8u);
    uint16_t count = p_rd_u16_le(s_bundle_buf + 12u);
    uint16_t w     = p_rd_u16_le(s_bundle_buf + 14u);
    uint16_t h     = p_rd_u16_le(s_bundle_buf + 16u);
    uint32_t hcrc  = p_rd_u32_le(s_bundle_buf + 28u);
    if (ver != 1u || count == 0u || w != POSE_W || h != POSE_H ||
        p_crc32(s_bundle_buf, 28u) != hcrc) {
        return revert_to_builtin_on_error(-4);
    }
    uint32_t table_end = POSE_HDR_BYTES + (uint32_t)count * POSE_ENTRY_BYTES;
    /* Reject count > POSE_MAX_ITEMS outright (same rule as pack_pose_s5.py; no silent truncation) */
    if ((uint32_t)count > POSE_MAX_ITEMS || table_end > nread) {
        return revert_to_builtin_on_error(-5);
    }

    s_bundle_len = nread;
    uint32_t take = ((uint32_t)count > POSE_MAX_ITEMS) ? POSE_MAX_ITEMS : (uint32_t)count;
    s_item_cnt = 0u;
    for (uint32_t i = 0u; i < take; ++i) {
        const uint8_t *e = s_bundle_buf + POSE_HDR_BYTES + i * POSE_ENTRY_BYTES;
        uint32_t off = p_rd_u32_le(e + 36u);
        uint32_t len = p_rd_u32_le(e + 40u);
        uint32_t crc = p_rd_u32_le(e + 44u);
        /* Overflow-safe bounds check (ai-code-review.md §2.5): reject corrupt bundle outright */
        if (off < table_end || off > nread || len == 0u || len > (nread - off)) {
            return revert_to_builtin_on_error(-6);
        }
        PoseEntryMeta *dst = &s_items[s_item_cnt];
        /* Entry name field is 32 B in the file; keep at most 31 chars bytes and sanitize UTF-8 so
         * a 32 B non-NUL field or byte-truncated/GBK third-party name never reaches the font engine. */
        p_sanitize_utf8_entry(dst->name, (uint32_t)sizeof(dst->name), (const char *)e, 31u);
        uint8_t inferred_ang = parse_group_and_angle(dst->name, dst->group, sizeof(dst->group));
        dst->category    = (e[32] <= POSE_CAT_CUSTOM) ? e[32] : POSE_CAT_CUSTOM;
        dst->flags       = e[33];
        dst->angle       = (e[34] != POSE_ANG_NONE && e[34] <= POSE_ANG_BACK) ? e[34] : inferred_ang;
        dst->data_offset = off;
        dst->data_len    = len;
        dst->data_crc32  = crc;
        s_item_cnt++;
    }
    if (s_item_cnt == 0u) {
        return revert_to_builtin_on_error(-6);
    }
    assign_item_groups();
    s_loaded_pack = pack_idx;
    s_meta_pack   = pack_idx;
    rebuild_filtered_list();
    return 0;
}

static int dir_scan_cb(const S5DirEntry *entry, void *ctx) {
    const char *dir_prefix = (const char *)ctx;
    if (!entry || (entry->attr & S5_DIR_ATTR_DIR) != 0u) return 1;
    if (s_pack_cnt >= POSE_MAX_PACKS) return 0;
    if (!p_str_ends_ci(entry->name, ".zpp"))
        return 1;
    if (entry->size < POSE_HDR_BYTES || entry->size > POSE_MAX_BUNDLE_BYTES)
        return 1;
    /* Prevent silent path truncation & enforce strict FAT32 8.3 (ai-code-review.md R1) */
    uint32_t plen = p_strlen(dir_prefix);
    uint32_t nlen = p_strlen(entry->name);
    if (plen + nlen >= sizeof(s_packs[0].path)) return 1;

    PosePackSlot *slot = &s_packs[s_pack_cnt];
    p_strcpy_n(slot->path, sizeof(slot->path), dir_prefix);
    p_strcat_n(slot->path, sizeof(slot->path), entry->name);
    if (s_fs && s_fs->validate_83 && s_fs->validate_83(slot->path) != 0)
        return 1;
    p_strcpy_n(slot->label, sizeof(slot->label), entry->name);
    /* Strip extension for clean menu label */
    for (uint32_t i = 0u; slot->label[i]; ++i) {
        if (slot->label[i] == '.') {
            slot->label[i] = '\0';
            break;
        }
    }
    s_pack_cnt++;
    return 1;
}

static void load_pack_names_file(const char *path) {
    if (!s_fs || !s_fs->read_all || s_pack_cnt == 0u) return;
    uint32_t nread = 0u;
    const uint32_t cap_max = (uint32_t)(sizeof(s_names_io_buf) - 1u);
    if (s_fs->read_all(path, s_names_io_buf, cap_max, &nread) != 0 ||
        nread == 0u) {
        return;
    }
    /* read_all has no out_eof flag: if we filled the whole buffer, the file may be larger and the
     * last line could be a partial tail. Drop back to the last newline so truncated half-lines
     * (or half UTF-8 tokens) never take effect. */
    if (nread >= cap_max) {
        uint32_t last_nl = 0u;
        int found_nl = 0;
        for (uint32_t k = 0u; k < nread; ++k) {
            if (s_names_io_buf[k] == '\n' || s_names_io_buf[k] == '\r') {
                last_nl = k;
                found_nl = 1;
            }
        }
        if (!found_nl) return;
        nread = last_nl; /* exclude the newline itself; loop below treats it as line end */
        while (nread > 0u && (s_names_io_buf[nread - 1u] == '\n' || s_names_io_buf[nread - 1u] == '\r'))
            nread--;
    }
    s_names_io_buf[nread] = 0u;
    uint32_t pos = 0u;
    /* Skip optional UTF-8 BOM (EF BB BF) */
    if (nread >= 3u && s_names_io_buf[0] == 0xEFu && s_names_io_buf[1] == 0xBBu && s_names_io_buf[2] == 0xBFu) {
        pos = 3u;
    }
    while (pos < nread) {
        uint32_t line_start = pos;
        while (pos < nread && s_names_io_buf[pos] != '\n' && s_names_io_buf[pos] != '\r') pos++;
        uint32_t line_end = pos;
        while (pos < nread && (s_names_io_buf[pos] == '\n' || s_names_io_buf[pos] == '\r')) pos++;

        /* Trim leading whitespace and skip empty/comment lines */
        while (line_start < line_end && (s_names_io_buf[line_start] == ' ' || s_names_io_buf[line_start] == '\t'))
            line_start++;
        if (line_start >= line_end || s_names_io_buf[line_start] == '#') continue;
        /* Reject lines with embedded NUL bytes: otherwise key "CUTE\0X" truncates to "CUTE" under C-string
         * compare (key injection), and value "清甜\0<GBK junk>" hides invalid bytes behind '\0'. */
        int line_has_nul = 0;
        for (uint32_t k = line_start; k < line_end; ++k) {
            if (s_names_io_buf[k] == 0u) {
                line_has_nul = 1;
                break;
            }
        }
        if (line_has_nul) continue;

        /* Find '=' separator */
        uint32_t eq = line_start;
        while (eq < line_end && s_names_io_buf[eq] != '=') eq++;
        if (eq <= line_start || eq + 1u >= line_end) continue;

        uint32_t k_end = eq;
        while (k_end > line_start && (s_names_io_buf[k_end - 1u] == ' ' || s_names_io_buf[k_end - 1u] == '\t'))
            k_end--;
        uint32_t v_start = eq + 1u;
        while (v_start < line_end && (s_names_io_buf[v_start] == ' ' || s_names_io_buf[v_start] == '\t'))
            v_start++;
        uint32_t v_end = line_end;
        while (v_end > v_start && (s_names_io_buf[v_end - 1u] == ' ' || s_names_io_buf[v_end - 1u] == '\t'))
            v_end--;
        /* Strip trailing inline comment introduced by whitespace + '#' (e.g. "CUTE = 清甜 # 注释").
         * '#' without a preceding space (e.g. "C#") stays part of the name. */
        for (uint32_t k = v_start; k < v_end; ++k) {
            if (s_names_io_buf[k] == '#' &&
                (k == v_start || s_names_io_buf[k - 1u] == ' ' || s_names_io_buf[k - 1u] == '\t')) {
                v_end = k;
                while (v_end > v_start && (s_names_io_buf[v_end - 1u] == ' ' || s_names_io_buf[v_end - 1u] == '\t'))
                    v_end--;
                break;
            }
        }
        if (k_end <= line_start || v_end <= v_start) continue;

        char key[16];
        uint32_t kl = k_end - line_start;
        if (kl >= sizeof(key)) continue; /* 8.3 stem <= 8 chars; overlong keys are typos, never prefix-match */
        for (uint32_t k = 0u; k < kl; ++k) key[k] = (char)s_names_io_buf[line_start + k];
        key[kl] = '\0';
        /* Strip optional ".ZPP" extension on key */
        for (uint32_t k = 0u; key[k]; ++k) {
            if (key[k] == '.') { key[k] = '\0'; break; }
        }

        uint8_t saved_end = s_names_io_buf[v_end];
        s_names_io_buf[v_end] = 0u;
        const char *val_str = (const char *)(s_names_io_buf + v_start);
        char drv = p_tolower(path[0]);
        for (uint32_t i = 0u; i < s_pack_cnt; ++i) {
            if (p_tolower(s_packs[i].path[0]) == drv && p_str_ieq(s_packs[i].label, key)) {
                (void)p_strcpy_utf8_n(s_pack_alias[i], sizeof(s_pack_alias[i]), val_str);
            }
        }
        s_names_io_buf[v_end] = saved_end;
    }
}

static void scan_sd_packs(void) {
    char prev_path[32];
    prev_path[0] = '\0';
    int32_t prev_pack_idx = s_pack_idx;
    uint32_t prev_cnt = s_pack_cnt;
    int had_prev_sd = (prev_pack_idx > 0 && (uint32_t)prev_pack_idx <= prev_cnt) ? 1 : 0;
    if (had_prev_sd) {
        p_strcpy_n(prev_path, sizeof(prev_path), s_packs[prev_pack_idx - 1].path);
    }

    /* Merge BOTH card slots (up to POSE_MAX_PACKS combined); do not skip B when A is non-empty. */
    s_pack_cnt = 0u;
    if (s_fs && s_fs->dir_list) {
        (void)s_fs->dir_list("A:\\POSES", dir_scan_cb, (void *)"A:\\POSES\\");
        if (s_pack_cnt < POSE_MAX_PACKS) {
            (void)s_fs->dir_list("B:\\POSES", dir_scan_cb, (void *)"B:\\POSES\\");
        }
    }

    /* FAT32 raw directory order is arbitrary: sort by full path so slot indices are deterministic. */
    for (uint32_t i = 1u; i < s_pack_cnt; ++i) {
        PosePackSlot key;
        p_memcpy(&key, &s_packs[i], (uint32_t)sizeof(key));
        uint32_t j = i;
        while (j > 0u && p_strcmp_ci(s_packs[j - 1u].path, key.path) > 0) {
            p_memcpy(&s_packs[j], &s_packs[j - 1u], (uint32_t)sizeof(s_packs[j]));
            j--;
        }
        p_memcpy(&s_packs[j], &key, (uint32_t)sizeof(key));
    }

    /* Load optional UTF-8 custom pack display aliases (B first, A overrides) AFTER sorting */
    p_memset(s_pack_alias, 0u, (uint32_t)sizeof(s_pack_alias));
    load_pack_names_file("B:\\POSES\\NAMES.TXT");
    load_pack_names_file("A:\\POSES\\NAMES.TXT");

    int32_t new_idx = s_pack_idx;
    if (had_prev_sd) {
        /* Keep the SAME selected file across rescans even if new files shifted its slot index. */
        new_idx = 0;
        for (uint32_t i = 0u; i < s_pack_cnt; ++i) {
            if (p_str_ieq(s_packs[i].path, prev_path)) {
                new_idx = (int32_t)(i + 1u);
                break;
            }
        }
    } else if (new_idx < 0 || new_idx > (int32_t)s_pack_cnt) {
        new_idx = 0;
    }
    s_pack_idx = new_idx;
    if (had_prev_sd && new_idx > 0 && s_meta_pack == prev_pack_idx) {
        s_meta_pack = new_idx;
    }
    if (s_boot_ready && new_idx != prev_pack_idx) {
        kv_persist_ui_item(2u, new_idx);
        if (had_prev_sd && new_idx == 0) mark_ui_dirty(); /* Selected pack vanished -> Built-in */
    }
    s_loaded_pack = -1;
}

/* ========================= Mask Decode & OpenVG RGBA8888_PRE Baking ========================= */

static uint32_t get_active_item_index(void) {
    uint32_t cnt = __atomic_load_n(&s_filt_cnt, __ATOMIC_ACQUIRE);
    int32_t  idx = __atomic_load_n(&s_pose_idx, __ATOMIC_ACQUIRE);
    if (cnt > POSE_MAX_ITEMS) cnt = POSE_MAX_ITEMS;
    if (cnt == 0u || idx < 0 || (uint32_t)idx >= cnt) return 0u;
    uint32_t item_i = (uint32_t)s_filt_idx[idx];
    return (item_i < POSE_MAX_ITEMS) ? item_i : 0u;
}

static int ensure_active_mask_decoded(void) {
    if (!s_heap || !s_heap->alloc) return -1;
    if (!s_mask_buf) {
        s_mask_buf = (uint8_t *)s_heap->alloc(POSE_MASK_BYTES, 64u);
        if (!s_mask_buf) return -1;
    }
    if (s_loaded_pack != s_pack_idx) {
        (void)load_sd_pack(s_pack_idx);
    }
    uint32_t item_i = get_active_item_index();
    if (s_loaded_pack == 0) {
        (void)__atomic_add_fetch(&s_mask_seq, 1u, __ATOMIC_ACQ_REL);
        generate_builtin_pose(item_i % POSE_BUILTIN_COUNT, s_mask_buf);
        s_cur_flags = 0u;
        (void)__atomic_add_fetch(&s_mask_seq, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_mask_ready, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    if (!s_bundle_buf || item_i >= s_item_cnt) {
        revert_to_builtin_on_error(-2);
        (void)__atomic_add_fetch(&s_mask_seq, 1u, __ATOMIC_ACQ_REL);
        generate_builtin_pose(get_active_item_index() % POSE_BUILTIN_COUNT, s_mask_buf);
        s_cur_flags = 0u;
        (void)__atomic_add_fetch(&s_mask_seq, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_mask_ready, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
        return -2;
    }
    const PoseEntryMeta *it = &s_items[item_i];
    int err = 0;
    (void)__atomic_add_fetch(&s_mask_seq, 1u, __ATOMIC_ACQ_REL);
    if (it->data_offset > s_bundle_len || it->data_len > (s_bundle_len - it->data_offset)) {
        err = -3;
    } else {
        const uint8_t *src = s_bundle_buf + it->data_offset;
        if (it->data_crc32 != 0u && p_crc32(src, it->data_len) != it->data_crc32) {
            err = -4;
        } else if (zppos_rle_decode(src, it->data_len, s_mask_buf) != 0) {
            err = -5; /* s_mask_buf may be partially overwritten; revert repaints it cleanly */
        }
    }
    if (err != 0) {
        /* Entry payload corrupt: never keep serving a stale mask under new UI labels. */
        revert_to_builtin_on_error(err);
        generate_builtin_pose(get_active_item_index() % POSE_BUILTIN_COUNT, s_mask_buf);
        s_cur_flags = 0u;
        (void)__atomic_add_fetch(&s_mask_seq, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_mask_ready, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
        return err;
    }
    s_cur_flags = it->flags;
    (void)__atomic_add_fetch(&s_mask_seq, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_mask_ready, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
    return 0;
}

static uint32_t pack_premul_vg_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint32_t pr = ((uint32_t)r * (uint32_t)a + 127u) / 255u;
    uint32_t pg = ((uint32_t)g * (uint32_t)a + 127u) / 255u;
    uint32_t pb = ((uint32_t)b * (uint32_t)a + 127u) / 255u;
    /* DMP 0xC2 (VG_FMT_SRGBA_8888_PRE) expects memory byte order [R, G, B, A] on LE ARM,
     * so the little-endian uint32 word is A<<24 | B<<16 | G<<8 | R. */
    return ((uint32_t)a << 24) | (pb << 16) | (pg << 8) | pr;
}

static uint8_t resolve_rot_step(void) {
    if (s_rot_mode == (int32_t)POSE_ROT_AUTO) {
        /* Portrait-source entries are stored rotated 90 deg CW for vertical shooting;
         * display upright (0 deg) in landscape or user can pick 90/270 deg for vertical. */
        return ((s_cur_flags & POSE_FLAG_PORTRAIT_SRC) != 0u) ? 3u : 0u;
    }
    if (s_rot_mode == (int32_t)POSE_ROT_90)  return 1u;
    if (s_rot_mode == (int32_t)POSE_ROT_180) return 2u;
    if (s_rot_mode == (int32_t)POSE_ROT_270) return 3u;
    return 0u;
}

static void bake_rgba_buffer(void) {
    if (!s_mask_buf || !s_rgba_buf) return;

    static const uint8_t k_rgb[4][3] = {
        { 0xFFu, 0xB3u, 0x16u }, /* Amber (Lumix signature) */
        { 0xFFu, 0xFFu, 0xFFu }, /* White */
        { 0x44u, 0xDDu, 0x88u }, /* Green */
        { 0x44u, 0xCCu, 0xFFu }, /* Cyan */
    };
    static const uint8_t k_alpha[4] = { 0x44u, 0x66u, 0x99u, 0xDDu };

    uint32_t ci = (s_color >= 0 && s_color < 4) ? (uint32_t)s_color : 0u;
    uint32_t ai = (s_alpha >= 0 && s_alpha < 4) ? (uint32_t)s_alpha : 2u;
    uint8_t base_a = k_alpha[ai];
    uint8_t fine_a = (uint8_t)(((uint32_t)base_a * 65u) / 100u);
    uint8_t outl_a = (s_outline != 0) ? (uint8_t)(((uint32_t)base_a * 50u) / 100u) : 0u;

    uint32_t lut[4];
    lut[0] = 0u;
    lut[1] = (outl_a != 0u) ? pack_premul_vg_rgba(0x10u, 0x10u, 0x10u, outl_a) : 0u;
    lut[2] = pack_premul_vg_rgba(k_rgb[ci][0], k_rgb[ci][1], k_rgb[ci][2], base_a);
    lut[3] = pack_premul_vg_rgba(k_rgb[ci][0], k_rgb[ci][1], k_rgb[ci][2], fine_a);

    uint8_t rot = resolve_rot_step();
    int mir = (s_mirror != 0) ? 1 : 0;

    if (rot == 0u && !mir) {
        /* Fast path: direct bottom-up unpack for OpenVG */
        for (uint32_t y = 0u; y < POSE_H; ++y) {
            const uint8_t *srow = s_mask_buf + y * (POSE_W / 4u);
            uint32_t *drow = s_rgba_buf + (POSE_H - 1u - y) * POSE_W;
            for (uint32_t bx = 0u; bx < (POSE_W / 4u); ++bx) {
                uint8_t b = srow[bx];
                uint32_t x = bx << 2;
                drow[x + 0u] = lut[b & 3u];
                drow[x + 1u] = lut[(b >> 2) & 3u];
                drow[x + 2u] = lut[(b >> 4) & 3u];
                drow[x + 3u] = lut[(b >> 6) & 3u];
            }
        }
    } else if (rot == 0u || rot == 2u) {
        /* Horizontal mirror and/or 180 deg flip */
        for (uint32_t y = 0u; y < POSE_H; ++y) {
            uint32_t sy = (rot == 2u) ? (POSE_H - 1u - y) : y;
            const uint8_t *srow = s_mask_buf + sy * (POSE_W / 4u);
            uint32_t *drow = s_rgba_buf + (POSE_H - 1u - y) * POSE_W;
            int flip_x = (mir ^ (rot == 2u ? 1 : 0));
            for (uint32_t x = 0u; x < POSE_W; ++x) {
                uint32_t sx = flip_x ? (POSE_W - 1u - x) : x;
                uint8_t v = (uint8_t)((srow[sx >> 2] >> ((sx & 3u) * 2u)) & 3u);
                drow[x] = lut[v];
            }
        }
    } else {
        /* 90 deg CW (rot=1) or 270 deg CCW (rot=3): aspect-preserving fit inside 640x480.
         * Priority-preserving box coverage (2=main > 3=fine > 1=outline > 0) over the 0.75x
         * source cell prevents 1px portrait strokes from breaking on dropped rows/columns. */
        static const uint8_t k_prio[4] = { 0u, 1u, 3u, 2u };
        p_memset(s_rgba_buf, 0u, POSE_RGBA_BYTES);
        /* Rotated 480x640 scaled by 3/4 -> 360x480 centered at x = 140..499 */
        for (uint32_t dy = 0u; dy < POSE_H; ++dy) {
            uint32_t *drow = s_rgba_buf + (POSE_H - 1u - dy) * POSE_W;
            uint32_t sx0 = (dy * POSE_W) / POSE_H;
            uint32_t sx1 = ((dy + 1u) * POSE_W) / POSE_H;
            if (sx1 <= sx0) sx1 = sx0 + 1u;
            if (sx1 > POSE_W) sx1 = POSE_W;
            for (uint32_t dx = 0u; dx < 360u; ++dx) {
                uint32_t sy0 = (dx * POSE_H) / 360u;
                uint32_t sy1 = ((dx + 1u) * POSE_H) / 360u;
                if (sy1 <= sy0) sy1 = sy0 + 1u;
                if (sy1 > POSE_H) sy1 = POSE_H;
                uint8_t best_v = 0u;
                uint8_t best_p = 0u;
                for (uint32_t sxb = sx0; sxb < sx1; ++sxb) {
                    uint32_t sx = (rot == 1u) ? sxb : (POSE_W - 1u - sxb);
                    for (uint32_t syb = sy0; syb < sy1; ++syb) {
                        uint32_t sy = (rot == 1u) ? (POSE_H - 1u - syb) : syb;
                        if (mir) sy = POSE_H - 1u - sy;
                        uint32_t idx = sy * POSE_W + sx;
                        uint8_t v = (uint8_t)((s_mask_buf[idx >> 2] >> ((idx & 3u) * 2u)) & 3u);
                        if (k_prio[v] > best_p) {
                            best_p = k_prio[v];
                            best_v = v;
                        }
                    }
                }
                drow[140u + dx] = lut[best_v];
            }
        }
    }

    if (s_sys && s_sys->dcache_clean) {
        s_sys->dcache_clean((uint32_t)(uintptr_t)s_rgba_buf, POSE_RGBA_BYTES);
    }
}

static int retire_vg_handle(uint32_t img, uint32_t dpy, uint32_t ctx, uint32_t dpy_epoch) {
    if (img == 0u) return 1;
    uint32_t cur_dpy_ep = __atomic_load_n(&s_dpy_epoch, __ATOMIC_ACQUIRE);
    if (dpy_epoch != cur_dpy_ep) return 1; /* Display already terminated; no vgDestroyImage needed */
    int free_i = -1;
    for (uint32_t i = 0u; i < POSE_MAX_RETIRE; ++i) {
        if (s_retire[i].img == img && s_retire[i].ctx == ctx && s_retire[i].epoch == dpy_epoch) {
            return 1;
        }
        if (s_retire[i].img == 0u || s_retire[i].epoch != cur_dpy_ep) {
            if (s_retire[i].img != 0u) {
                s_retire[i].img = 0u;
                s_retire[i].dpy = 0u;
                s_retire[i].ctx = 0u;
                s_retire[i].epoch = 0u;
                if (s_retire_cnt > 0u) (void)__atomic_sub_fetch(&s_retire_cnt, 1u, __ATOMIC_RELEASE);
            }
            if (free_i < 0) free_i = (int)i;
        }
    }
    if (free_i < 0) return 0;
    s_retire[free_i].dpy   = dpy;
    s_retire[free_i].ctx   = ctx;
    s_retire[free_i].epoch = dpy_epoch;
    __asm__ volatile("dmb sy" ::: "memory");
    s_retire[free_i].img   = img;
    (void)__atomic_add_fetch(&s_retire_cnt, 1u, __ATOMIC_RELEASE);
    return 1;
}

static void drain_retired_vg_handles(int allow_vg_destroy, uint32_t cur_dpy, uint32_t cur_ctx, uint32_t cur_dpy_ep) {
    if (__atomic_load_n(&s_retire_cnt, __ATOMIC_ACQUIRE) == 0u) return;
    int did_finish = 0;
    uint32_t remain = 0u;
    for (uint32_t i = 0u; i < POSE_MAX_RETIRE; ++i) {
        uint32_t img = s_retire[i].img;
        if (img == 0u) continue;
        if (s_retire[i].epoch != cur_dpy_ep) {
            s_retire[i].img = 0u; s_retire[i].dpy = 0u; s_retire[i].ctx = 0u; s_retire[i].epoch = 0u;
        } else if (allow_vg_destroy && cur_dpy != 0u && cur_ctx != 0u &&
                   s_retire[i].dpy == cur_dpy && s_retire[i].ctx == cur_ctx) {
            if (!did_finish) {
                fw_vg_finish();
                did_finish = 1;
            }
            fw_vg_destroy_image(img);
            s_retire[i].img = 0u; s_retire[i].dpy = 0u; s_retire[i].ctx = 0u; s_retire[i].epoch = 0u;
        } else {
            remain++;
        }
    }
    __asm__ volatile("dmb sy" ::: "memory");
    __atomic_store_n(&s_retire_cnt, remain, __ATOMIC_RELEASE);
}

static int has_live_retired_vg_handles(uint32_t cur_dpy_ep) {
    if (__atomic_load_n(&s_retire_cnt, __ATOMIC_ACQUIRE) == 0u) return 0;
    for (uint32_t i = 0u; i < POSE_MAX_RETIRE; ++i) {
        if (s_retire[i].img != 0u && s_retire[i].epoch == cur_dpy_ep) return 1;
    }
    return 0;
}

static void invalidate_retired_for_ctx(uint32_t dpy, uint32_t ctx, int all_in_dpy) {
    if (__atomic_load_n(&s_retire_cnt, __ATOMIC_ACQUIRE) == 0u) return;
    uint32_t remain = 0u;
    for (uint32_t i = 0u; i < POSE_MAX_RETIRE; ++i) {
        if (s_retire[i].img == 0u) continue;
        int match = all_in_dpy
                  ? (dpy == 0u || s_retire[i].dpy == 0u || s_retire[i].dpy == dpy)
                  : (ctx == 0u || s_retire[i].ctx == 0u || s_retire[i].ctx == ctx);
        if (match) {
            s_retire[i].img = 0u; s_retire[i].dpy = 0u; s_retire[i].ctx = 0u; s_retire[i].epoch = 0u;
        } else {
            remain++;
        }
    }
    __asm__ volatile("dmb sy" ::: "memory");
    __atomic_store_n(&s_retire_cnt, remain, __ATOMIC_RELEASE);
}

static void release_gpu_and_heap(int allow_vg_destroy) {
    uint32_t cur_epoch  = __atomic_load_n(&s_egl_epoch, __ATOMIC_ACQUIRE);
    uint32_t cur_dpy_ep = __atomic_load_n(&s_dpy_epoch, __ATOMIC_ACQUIRE);
    int vg_api_ok = (allow_vg_destroy && fw_egl_query_api() == EGL_OPENVG_API) ? 1 : 0;
    uint32_t cur_dpy = vg_api_ok ? fw_egl_get_cur_dpy() : 0u;
    uint32_t cur_ctx = vg_api_ok ? fw_egl_get_cur_ctx() : 0u;
    drain_retired_vg_handles(vg_api_ok, cur_dpy, cur_ctx, cur_dpy_ep);
    for (uint32_t i = 0u; i < POSE_MAX_RETIRE; ++i) {
        s_retire[i].img = 0u; s_retire[i].dpy = 0u; s_retire[i].ctx = 0u; s_retire[i].epoch = 0u;
    }
    __atomic_store_n(&s_retire_cnt, 0u, __ATOMIC_RELEASE);

    uint32_t img = __atomic_load_n(&s_vg_img, __ATOMIC_ACQUIRE);
    if (img != 0u) {
        if (vg_api_ok && s_vg_epoch == cur_epoch &&
            cur_dpy != 0u && cur_ctx != 0u &&
            cur_dpy == s_vg_dpy && cur_ctx == s_vg_ctx) {
            fw_vg_finish();
            fw_vg_destroy_image(img);
        }
        s_vg_dpy   = 0u;
        s_vg_ctx   = 0u;
        s_vg_epoch = 0u;
        __asm__ volatile("dmb sy" ::: "memory");
        __atomic_store_n(&s_vg_img, 0u, __ATOMIC_RELEASE);
    }
    /* Drain in-flight OpenVG DMA before releasing zero-copy backing heap, even when handles owned
     * by other still-alive contexts cannot be vgDestroy'd from here (Iron Rule #11). Never call
     * bare vgFinish() without a live EGL context or a zero-copy buffer to protect. */
    if (vg_api_ok && cur_dpy != 0u && cur_ctx != 0u && s_rgba_buf != 0) {
        fw_vg_finish();
    }
    if (s_heap && s_heap->free) {
        if (s_rgba_buf)   { s_heap->free(s_rgba_buf);   s_rgba_buf   = 0; }
        if (s_mask_buf)   { s_heap->free(s_mask_buf);   s_mask_buf   = 0; }
        if (s_bundle_buf) { s_heap->free(s_bundle_buf); s_bundle_buf = 0; }
    }
    s_bundle_len  = 0u;
    s_mask_ready  = 0u;
    s_img_dirty   = 1u;
    s_loaded_pack = -1;
}

/* Chained EGL lifecycle hooks (core-engineering.md §3.3.1 / Pitfall #7):
 * Panasonic DMP GPU resets its handle allocator back to slot 0 on eglTerminate (Sleep) and
 * eglDestroyContext (mode switch), so the newly created context often receives the EXACT SAME
 * (dpy, ctx) values as before sleep. Always invalidate s_vg_img WITHOUT calling vgDestroyImage! */
static uint32_t pose_hook_egl_terminate(uint32_t dpy) {
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (!s_deinited) {
        (void)__atomic_add_fetch(&s_dpy_epoch, 1u, __ATOMIC_ACQ_REL);
        invalidate_retired_for_ctx(dpy, 0u, 1);
        if (s_vg_dpy == 0u || dpy == 0u || dpy == s_vg_dpy) {
            (void)__atomic_add_fetch(&s_egl_epoch, 1u, __ATOMIC_ACQ_REL);
            s_vg_dpy    = 0u;
            s_vg_ctx    = 0u;
            s_vg_epoch  = 0u;
            s_img_dirty = 1u;
            __asm__ volatile("dmb sy" ::: "memory");
            __atomic_store_n(&s_vg_img, 0u, __ATOMIC_RELEASE);
        }
    }
    egl_term_fn next = s_next_egl_term;
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
    return next ? next(dpy) : 0u;
}

static uint32_t pose_hook_egl_destroy_ctx(uint32_t dpy, uint32_t ctx) {
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (!s_deinited) {
        /* Only invalidate retired handles belonging to THIS destroyed ctx; do NOT bump s_dpy_epoch
         * so retired handles on other still-alive contexts remain destroyable when returning to them. */
        invalidate_retired_for_ctx(dpy, ctx, 0);
        if (ctx == s_vg_ctx || s_vg_ctx == 0u || ctx == 0u) {
            (void)__atomic_add_fetch(&s_egl_epoch, 1u, __ATOMIC_ACQ_REL);
            s_vg_dpy    = 0u;
            s_vg_ctx    = 0u;
            s_vg_epoch  = 0u;
            s_img_dirty = 1u;
            __asm__ volatile("dmb sy" ::: "memory");
            __atomic_store_n(&s_vg_img, 0u, __ATOMIC_RELEASE);
        }
    }
    egl_dctx_fn next = s_next_egl_dctx;
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
    return next ? next(dpy, ctx) : 0u;
}

/* Chained eglSwapBuffers tail hook: runs on EVERY swap even when Luminol menu is open or the
 * user switched to Playback (where Core never calls passive HUD on_render callbacks).
 * Core's ui_hook_egl_swap is the head node and runs first; our HUD was already hidden via
 * sync_hud_visibility() on disable, so 0 HUD pixels were drawn. Destroy s_vg_img (and any
 * deferred-retirement handles) ONLY on their exact owning OpenVG context + EGL_OPENVG_API,
 * or retire them if their epoch already ended; never drop handles on GLES/alien contexts. */
static uint32_t pose_hook_egl_swap(uint32_t dpy, uint32_t surf) {
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (!s_deinited) {
        uint32_t cur_ret = __atomic_load_n(&s_retire_cnt, __ATOMIC_ACQUIRE);
        uint32_t img     = __atomic_load_n(&s_vg_img, __ATOMIC_ACQUIRE);
        int need_disable_teardown = (!__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE) && img != 0u) ? 1 : 0;
        if (cur_ret != 0u || need_disable_teardown) {
            uint32_t cur_epoch  = __atomic_load_n(&s_egl_epoch, __ATOMIC_ACQUIRE);
            uint32_t cur_dpy_ep = __atomic_load_n(&s_dpy_epoch, __ATOMIC_ACQUIRE);
            int vg_api_ok = (fw_egl_query_api() == EGL_OPENVG_API) ? 1 : 0;
            uint32_t cur_dpy = vg_api_ok ? fw_egl_get_cur_dpy() : 0u;
            uint32_t cur_ctx = vg_api_ok ? fw_egl_get_cur_ctx() : 0u;
            if (cur_ret != 0u) {
                drain_retired_vg_handles(vg_api_ok, cur_dpy, cur_ctx, cur_dpy_ep);
            }
            if (need_disable_teardown) {
                int retire = 0;
                if (s_vg_epoch != cur_epoch) {
                    /* Context already torn down via eglTerminate / eglDestroyContext: retire without VG call */
                    retire = 1;
                } else if (vg_api_ok && cur_dpy != 0u && cur_ctx != 0u &&
                           cur_dpy == s_vg_dpy && cur_ctx == s_vg_ctx) {
                    fw_vg_finish();
                    fw_vg_destroy_image(img);
                    retire = 1;
                }
                if (retire) {
                    /* Clear metadata + full barrier BEFORE retiring s_vg_img so timer frees s_rgba_buf safely */
                    s_vg_dpy    = 0u;
                    s_vg_ctx    = 0u;
                    s_vg_epoch  = 0u;
                    s_img_dirty = 1u;
                    __asm__ volatile("dmb sy" ::: "memory");
                    __atomic_store_n(&s_vg_img, 0u, __ATOMIC_RELEASE);
                }
            }
        }
    }
    egl_swap_fn next = s_next_egl_swap;
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
    return next ? next(dpy, surf) : 0u;
}

/* Fit 640x480 (4:3 square-pixel) pose canvas uniformly inside a target framing box so human
 * proportions stay 1:1 (zero horizontal stretching on 3:2 LCD, 4:3 EVF, or 16:9 HDMI). */
static void fit_4_3_in_box(int32_t box_x, int32_t box_y, int32_t box_w, int32_t box_h,
                           int32_t *out_x, int32_t *out_y, int32_t *out_w, int32_t *out_h) {
    int32_t dw = box_w;
    int32_t dh = box_h;
    if (box_w * 3 >= box_h * 4) {
        dh = box_h;
        dw = (box_h * 4) / 3;
    } else {
        dw = box_w;
        dh = (box_w * 3) / 4;
    }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    *out_x = box_x + (box_w - dw) / 2;
    *out_y = box_y + (box_h - dh) / 2;
    *out_w = dw;
    *out_h = dh;
}

/* ========================= OpenVG HUD Renderer ========================= */

static const char *angle_tr_key(uint8_t ang) {
    switch (ang) {
    case POSE_ANG_FRONT: return "pose.ang_front";
    case POSE_ANG_DIAG:  return "pose.ang_diag";
    case POSE_ANG_SIDE:  return "pose.ang_side";
    case POSE_ANG_HIGH:  return "pose.ang_high";
    case POSE_ANG_LOW:   return "pose.ang_low";
    case POSE_ANG_BACK:  return "pose.ang_back";
    default:             return "pose.ang_none";
    }
}

static void pose_hud_render_inner(int32_t vp_w, int32_t vp_h) {
    if (s_deinited || !s_ui) return;

    uint32_t cur_dpy    = fw_egl_get_cur_dpy();
    uint32_t cur_ctx    = fw_egl_get_cur_ctx();
    uint32_t cur_epoch  = __atomic_load_n(&s_egl_epoch, __ATOMIC_ACQUIRE);
    uint32_t cur_dpy_ep = __atomic_load_n(&s_dpy_epoch, __ATOMIC_ACQUIRE);

    /* First reclaim any deferred-retirement VGImages owned by this OpenVG context (or dead display) */
    drain_retired_vg_handles(1, cur_dpy, cur_ctx, cur_dpy_ep);

    /* Disabled state is already hidden by sync_hud_visibility() (so Core does not even call us);
     * VGImage teardown runs in pose_hook_egl_swap. Never call set_hud_visible() inside on_render,
     * and never retire active s_vg_img into s_retire[] when disabled (swap hook handles it). */
    if (!__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) return;

    /* Context or EGL epoch changed -> either discard dead epoch handle or defer-retire live handle
     * from the previous OpenVG context so it is destroyed on return (never leaked) and drain DMP
     * GPU pipeline with vgFinish() before s_rgba_buf can be re-baked (Iron Rule #12). */
    uint32_t cur_vg = __atomic_load_n(&s_vg_img, __ATOMIC_ACQUIRE);
    if (cur_vg != 0u && (s_vg_dpy != cur_dpy || s_vg_ctx != cur_ctx || s_vg_epoch != cur_epoch)) {
        if (s_vg_epoch == cur_epoch) {
            if (!retire_vg_handle(cur_vg, s_vg_dpy, s_vg_ctx, cur_dpy_ep)) {
                /* Retire table saturated by >4 simultaneous live contexts: avoid leaking or clobbering */
                return;
            }
            fw_vg_finish();
        }
        s_vg_dpy    = 0u;
        s_vg_ctx    = 0u;
        s_vg_epoch  = 0u;
        s_img_dirty = 1u;
        __asm__ volatile("dmb sy" ::: "memory");
        __atomic_store_n(&s_vg_img, 0u, __ATOMIC_RELEASE);
        cur_vg = 0u;
    }

    if (!__atomic_load_n(&s_mask_ready, __ATOMIC_ACQUIRE)) return;
    /* Guard degenerate viewport dimensions (ai-code-review.md Module C) */
    if (vp_w < 64 || vp_h < 64) return;
    if (s_key && s_key->is_live_shooting_view && !s_key->is_live_shooting_view())
        return;
    if (cur_dpy == 0u || cur_ctx == 0u) return;
    uint32_t cur_surf = fw_egl_get_cur_surf(EGL_DRAW);

    /* Non-blocking SMP buffer gate: guarantees free_idle_heap_if_safe() cannot free s_rgba_buf
     * or s_mask_buf while we bake or upload a VGImage on this core. */
    if (!pose_buf_try_acquire()) return;
    if (!__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&s_mask_ready, __ATOMIC_ACQUIRE)) {
        pose_buf_release();
        return;
    }

    if (!s_rgba_buf && s_heap && s_heap->alloc) {
        /* 128B alignment strictly required by DMP vgCreateImageStandardDataDMP (Pitfall #6) */
        s_rgba_buf = (uint32_t *)s_heap->alloc(POSE_RGBA_BYTES, 128u);
        __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
    }

    cur_vg = __atomic_load_n(&s_vg_img, __ATOMIC_ACQUIRE);
    if (s_rgba_buf && (__atomic_load_n(&s_img_dirty, __ATOMIC_ACQUIRE) || cur_vg == 0u)) {
        uint32_t seq1 = __atomic_load_n(&s_mask_seq, __ATOMIC_ACQUIRE);
        if ((seq1 & 1u) == 0u && s_mask_buf) {
            if (cur_vg != 0u) {
                fw_vg_finish();
                fw_vg_destroy_image(cur_vg);
                s_vg_dpy   = 0u;
                s_vg_ctx   = 0u;
                s_vg_epoch = 0u;
                __asm__ volatile("dmb sy" ::: "memory");
                __atomic_store_n(&s_vg_img, 0u, __ATOMIC_RELEASE);
                cur_vg = 0u;
            }
            /* Clear dirty BEFORE baking so any concurrent style/mirror/mask change during bake
             * sets s_img_dirty=1 again and is never lost. */
            __atomic_store_n(&s_img_dirty, 0u, __ATOMIC_RELEASE);
            __asm__ volatile("dmb sy" ::: "memory");
            bake_rgba_buffer();
            uint32_t seq2 = __atomic_load_n(&s_mask_seq, __ATOMIC_ACQUIRE);
            if (seq2 != seq1) {
                /* Mask changed concurrently mid-bake: skip uploading torn s_rgba_buf so we never
                 * flash a half-old/half-new ghost frame; retry cleanly on the very next swap. */
                __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
            } else {
                uint32_t new_vg = fw_vg_create_std_img(VG_FMT_SRGBA_8888_PRE,
                                                       (int32_t)POSE_W, (int32_t)POSE_H,
                                                       POSE_RGBA_BYTES, s_rgba_buf,
                                                       VG_IMAGE_QUAL_BETTER);
                if (new_vg != 0u) {
                    s_vg_dpy   = cur_dpy;
                    s_vg_ctx   = cur_ctx;
                    s_vg_epoch = cur_epoch;
                    __asm__ volatile("dmb sy" ::: "memory");
                    __atomic_store_n(&s_vg_img, new_vg, __ATOMIC_RELEASE);
                    cur_vg = new_vg;
                } else {
                    __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
                }
            }
        }
    }

    int32_t surf_h = (vp_h == 640) ? 768 : vp_h;
    if (s_ui->fw_egl_query_surface && cur_surf != 0u) {
        int32_t qh = 0;
        if (s_ui->fw_egl_query_surface(cur_dpy, cur_surf, EGL_HEIGHT, &qh) &&
            qh >= 240 && qh <= 2160) {
            surf_h = qh;
        }
    }

    if (cur_vg != 0u) {
        int32_t box_x = 0, box_y = 0, box_w = vp_w, box_h = vp_h;
        if (s_frame_mode == (int32_t)POSE_FRAME_16_9) {
            box_h = (vp_w * 9) / 16;
            if (box_h > vp_h) {
                box_h = vp_h;
                box_w = (vp_h * 16) / 9;
                box_x = (vp_w - box_w) / 2;
            } else {
                box_y = (vp_h - box_h) / 2;
            }
        } else if (s_frame_mode == (int32_t)POSE_FRAME_3_2) {
            /* 3:2 Safe Full: 24px top/bottom margin clears native S5 shooting parameter bars */
            int32_t m_y = (vp_h >= 240) ? ((vp_h * 24) / 640) : 0;
            box_y = m_y;
            box_h = vp_h - m_y * 2;
        }
        int32_t dst_x = 0, dst_y_top = 0, dst_w = vp_w, dst_h = vp_h;
        fit_4_3_in_box(box_x, box_y, box_w, box_h, &dst_x, &dst_y_top, &dst_w, &dst_h);
        int32_t dst_y_vg = surf_h - dst_y_top - dst_h;
        fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_IMAGE_U2S);
        fw_vg_load_identity();
        fw_vg_translate((float)dst_x, (float)dst_y_vg);
        fw_vg_scale((float)dst_w / (float)POSE_W, (float)dst_h / (float)POSE_H);
        fw_vg_draw_subimg(cur_vg, 0, 0, (int32_t)POSE_W, (int32_t)POSE_H);
        fw_vg_load_identity(); /* Leave VG_MATRIX_IMAGE_U2S clean for any sibling HUD */
        fw_vg_seti(VG_MATRIX_MODE, (int32_t)VG_MATRIX_PATH_U2S);
        fw_vg_load_identity();
        /* Defense-in-depth (core-engineering.md §3.3.1 #6): consume & self-heal VG_BAD_HANDLE_ERROR */
        if (fw_vg_get_error() == VG_BAD_HANDLE_ERROR) {
            s_vg_dpy    = 0u;
            s_vg_ctx    = 0u;
            s_vg_epoch  = 0u;
            s_img_dirty = 1u;
            __asm__ volatile("dmb sy" ::: "memory");
            __atomic_store_n(&s_vg_img, 0u, __ATOMIC_RELEASE);
        }
    }

    /* Optional compact corner status pill (top-left, avoids native center/bottom OSD) */
    if (s_show_badge && s_ui->gfx_fill_rrect && s_ui->gfx_draw_text) {
        char pill[48];
        pill[0] = '\0';
        uint32_t fcnt = __atomic_load_n(&s_filt_cnt, __ATOMIC_ACQUIRE);
        if (fcnt == 0u || fcnt > POSE_MAX_ITEMS) fcnt = 1u;
        int32_t pidx = __atomic_load_n(&s_pose_idx, __ATOMIC_ACQUIRE);
        if (pidx < 0 || (uint32_t)pidx >= fcnt) pidx = 0;
        p_strcat_n(pill, sizeof(pill), "POSE ");
        p_append_u32(pill, sizeof(pill), (uint32_t)(pidx + 1));
        p_strcat_n(pill, sizeof(pill), "/");
        p_append_u32(pill, sizeof(pill), fcnt);
        uint32_t item_i = get_active_item_index();
        if (item_i < s_item_cnt && s_items[item_i].angle != POSE_ANG_NONE) {
            p_strcat_n(pill, sizeof(pill), " ");
            p_strcat_n(pill, sizeof(pill), S5_UI_TR(s_ui, angle_tr_key(s_items[item_i].angle)));
        }
        if (s_mirror) p_strcat_n(pill, sizeof(pill), " [M]");

        int32_t tw = s_ui->gfx_measure_text ? s_ui->gfx_measure_text(1u, pill) : 140;
        int32_t pw = tw + 20;
        int32_t px = 18;
        int32_t py = 14;
        s_ui->gfx_fill_rrect(px, py, pw, 30, 6, 0x00000099u);
        s_ui->gfx_draw_text(px + 10, py + 3, 1u, S5_UI_COL_AMBER, pill);
    }
    pose_buf_release();
}

static void pose_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (!s_deinited) {
        pose_hud_render_inner(vp_w, vp_h);
    }
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
}

static void sync_hud_visibility(void) {
    if (s_deinited || !s_ui || s_hud_h < 0) return;
    int live = (s_key && s_key->is_live_shooting_view) ? s_key->is_live_shooting_view() : 1;
    /* Hide HUD immediately on disable or leaving Live View. VGImage cleanup runs independently
     * in pose_hook_egl_swap on the very next swap regardless of menu/playback state. */
    int want = (s_enabled && s_mask_ready && live) ? 1 : 0;
    if ((uint8_t)want != s_hud_vis_cur) {
        s_hud_vis_cur = (uint8_t)want;
        (void)s_ui->set_hud_visible(s_hud_h, want);
    }
}

static void free_idle_heap_if_safe(void) {
    /* Whenever disabled:
     *   - Pure-CPU buffers (s_bundle_buf 512 KiB + s_mask_buf 75 KiB) are NEVER read by DMP GPU
     *     and can be freed IMMEDIATELY even if a GLES/other-ctx swap is still holding s_vg_img.
     *   - Zero-copy GPU backing buffer (s_rgba_buf 1.17 MiB) is freed ONLY once s_vg_img == 0
     *     and no live retired VGImage handles remain in the current EGL epoch.
     * Single CAS (0 -> POSE_GATE_FREEING) guarantees zero UAF vs in-flight render or SD/RLE jobs. */
    if (__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
        return;
    }
    uint32_t cur_dpy_ep = __atomic_load_n(&s_dpy_epoch, __ATOMIC_ACQUIRE);
    int gpu_busy = (__atomic_load_n(&s_vg_img, __ATOMIC_ACQUIRE) != 0u ||
                    has_live_retired_vg_handles(cur_dpy_ep)) ? 1 : 0;
    int have_cpu_bufs = (s_mask_buf != 0 || s_bundle_buf != 0) ? 1 : 0;
    int have_gpu_buf  = (!gpu_busy && s_rgba_buf != 0) ? 1 : 0;
    if (!have_cpu_bufs && !have_gpu_buf) {
        if (!gpu_busy) s_want_free_idle = 0u;
        return;
    }
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&s_buf_gate, &expected, POSE_GATE_FREEING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (!__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
        cur_dpy_ep = __atomic_load_n(&s_dpy_epoch, __ATOMIC_ACQUIRE);
        gpu_busy = (__atomic_load_n(&s_vg_img, __ATOMIC_ACQUIRE) != 0u ||
                    has_live_retired_vg_handles(cur_dpy_ep)) ? 1 : 0;
        if (s_heap && s_heap->free) {
            if (s_mask_buf)   { s_heap->free(s_mask_buf);   s_mask_buf   = 0; }
            if (s_bundle_buf) { s_heap->free(s_bundle_buf); s_bundle_buf = 0; }
            if (!gpu_busy && s_rgba_buf) {
                s_heap->free(s_rgba_buf);
                s_rgba_buf = 0;
            }
        }
        s_bundle_len = 0u;
        __atomic_store_n(&s_mask_ready, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
        /* Mark SD bundle as needing reload on next enable, WITHOUT calling load_builtin_catalog()
         * (which would clobber the user's active SD pose_idx, cat_filter, and menu item labels). */
        if (s_loaded_pack > 0) {
            s_loaded_pack = -1;
        }
        if (!gpu_busy) {
            s_want_free_idle = 0u;
        }
    }
    __atomic_store_n(&s_buf_gate, 0u, __ATOMIC_RELEASE);
}

static void pose_async_step_job(void *ctx);

static void schedule_async_step(uint8_t step, uint32_t delay_ms) {
    if (s_deinited || step == 0u || !s_sched || !s_sched->post_deferred) return;
    /* Pipeline is strictly 1(scan) -> 2(load) -> 3(decode): promote atomically/monotonically
     * so a concurrent decode request (3) never overwrites a pending scan (1) or pack load (2). */
    for (;;) {
        uint8_t cur = __atomic_load_n(&s_async_state, __ATOMIC_ACQUIRE);
        if (cur != 0u && step >= cur) break;
        if (__atomic_compare_exchange_n(&s_async_state, &cur, step, 1,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    /* Coalesce onto at most 1 queued job slot so rapid dial spins never exhaust S5_SCHED_MAX_JOBS */
    if (__atomic_exchange_n(&s_job_queued, 1u, __ATOMIC_ACQ_REL) == 0u) {
        if (s_sched->post_deferred(delay_ms, S5_SCHED_PRIO_LOW, pose_async_step_job, 0) != 0) {
            __atomic_store_n(&s_job_queued, 0u, __ATOMIC_RELEASE);
        }
    }
}

static void pose_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx;
    (void)now_ms;
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (!s_deinited) {
        free_idle_heap_if_safe();
        /* Self-heal if Core deferred queue was transiently full when a step was requested */
        if (__atomic_load_n(&s_async_state, __ATOMIC_ACQUIRE) != 0u &&
            s_sched && s_sched->post_deferred &&
            __atomic_exchange_n(&s_job_queued, 1u, __ATOMIC_ACQ_REL) == 0u) {
            if (s_sched->post_deferred(0u, S5_SCHED_PRIO_LOW, pose_async_step_job, 0) != 0) {
                __atomic_store_n(&s_job_queued, 0u, __ATOMIC_RELEASE);
            }
        }
        sync_hud_visibility();
    }
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
}

/* Chunked deferred state machine: keeps each s5_sched tick well under the 4 ms budget */
static void pose_async_step_inner(void) {
    uint8_t st = __atomic_exchange_n(&s_async_state, 0u, __ATOMIC_ACQ_REL);
    if (st == 1u) {
        scan_sd_packs();
        if (s_want_rescan) {
            s_want_rescan = 0u;
            /* Respect an explicit Built-in (s_pack_idx == 0) choice: rescanning must never
             * silently switch the user over to SD pack #1. */
            if (s_ui && s_ui->toast) s_ui->toast("pose.t_scan_ok", 1200u);
        }
        schedule_async_step(2u, 10u);
    } else if (st == 2u) {
        (void)load_sd_pack(s_pack_idx);
        if (__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
            schedule_async_step(3u, 10u);
        } else {
            /* Disabled: keep s_items metadata (so menu labels show pose names) but release
             * the 512 KiB bundle bytes immediately; mask/RGBA freed after releasing s_buf_gate. */
            s_want_free_idle = 1u;
            if (s_bundle_buf && s_heap && s_heap->free) {
                s_heap->free(s_bundle_buf);
                s_bundle_buf = 0;
            }
            s_bundle_len = 0u;
            if (s_loaded_pack > 0) s_loaded_pack = -1;
            sync_hud_visibility();
            if (s_ui && s_ui->is_open && s_ui->is_open()) s_ui->invalidate();
        }
    } else if (st == 3u) {
        if (__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) (void)ensure_active_mask_decoded();
        sync_hud_visibility();
        if (s_ui && s_ui->is_open && s_ui->is_open()) s_ui->invalidate();
    }
}

static void pose_async_step_job(void *ctx) {
    (void)ctx;
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    __atomic_store_n(&s_job_queued, 0u, __ATOMIC_RELEASE);
    if (!s_deinited) {
        if (pose_buf_try_acquire()) {
            pose_async_step_inner();
            pose_buf_release();
            if (!__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
                free_idle_heap_if_safe();
            }
        }
    }
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
}

/* ========================= Pose Navigation & Live View Shortcuts ========================= */

static void show_pose_toast(void) {
    if (!s_ui || !s_ui->toast) return;
    char msg[48];
    msg[0] = '\0';
    uint32_t fcnt = __atomic_load_n(&s_filt_cnt, __ATOMIC_ACQUIRE);
    if (fcnt == 0u || fcnt > POSE_MAX_ITEMS) fcnt = 1u;
    int32_t pidx = __atomic_load_n(&s_pose_idx, __ATOMIC_ACQUIRE);
    if (pidx < 0 || (uint32_t)pidx >= fcnt) pidx = 0;
    p_strcat_n(msg, sizeof(msg), "POSE ");
    p_append_u32(msg, sizeof(msg), (uint32_t)(pidx + 1));
    p_strcat_n(msg, sizeof(msg), "/");
    p_append_u32(msg, sizeof(msg), fcnt);
    uint32_t item_i = get_active_item_index();
    if (item_i < s_item_cnt && s_items[item_i].angle != POSE_ANG_NONE) {
        p_strcat_n(msg, sizeof(msg), " ");
        p_strcat_n(msg, sizeof(msg), S5_UI_TR(s_ui, angle_tr_key(s_items[item_i].angle)));
    }
    s_ui->toast(msg, 1200u);
}

/* Persist under the exact Core PERSIST key (_ui.<item_id>) so s5_ui_cfg_load_owner and
 * s5_ui_cfg_save agree with shortcut changes. Core flushes dirty KV before power-off and
 * on menu close; never do SD writes inside a key dispatch callback. */
static void mark_ui_dirty(void) {
    if (s_ui && s_ui->mark_cfg_dirty) {
        s_ui->mark_cfg_dirty();
    }
}

static void kv_persist_ui_item(uint16_t item_id, int32_t val) {
    char key[16];
    p_strcpy_n(key, sizeof(key), "_ui.");
    p_append_u32(key, sizeof(key), (uint32_t)item_id);
    if (s_kv && s_kv->set_i32 && s_kv_h != S5_KV_INVALID_HANDLE)
        (void)s_kv->set_i32(s_kv_h, key, val);
}

/* Defer mask decode / SD load to the low-priority sched state machine (state 3 / state 2)
 * instead of doing SD I/O and RLE decode inside native key-dispatch callbacks. */
static void request_async_decode(void) {
    if (!s_enabled) return;
    schedule_async_step((s_loaded_pack != s_pack_idx) ? 2u : 3u, 0u);
}

static void step_pose(int32_t delta, int with_toast) {
    if (s_filt_cnt == 0u) return;
    int32_t n = (int32_t)s_filt_cnt;
    s_pose_idx = (s_pose_idx + delta) % n;
    if (s_pose_idx < 0) s_pose_idx += n;
    kv_persist_ui_item(4u, s_pose_idx);
    request_async_decode();
    sync_hud_visibility();
    if (with_toast) show_pose_toast();
}

static int cycle_angle_in_group(int with_toast) {
    if (s_filt_cnt == 0u) return 0;
    uint32_t cur_item = get_active_item_index();
    if (cur_item >= s_item_cnt) return 0;
    uint8_t gid = s_items[cur_item].group_id;
    for (uint32_t step = 1u; step < s_filt_cnt; ++step) {
        uint32_t fi = ((uint32_t)s_pose_idx + step) % s_filt_cnt;
        uint32_t cand = (uint32_t)s_filt_idx[fi];
        if (cand < s_item_cnt && s_items[cand].group_id == gid) {
            s_pose_idx = (int32_t)fi;
            kv_persist_ui_item(4u, s_pose_idx);
            request_async_decode();
            sync_hud_visibility();
            if (with_toast) show_pose_toast();
            return 1;
        }
    }
    if (with_toast && s_ui && s_ui->toast) {
        s_ui->toast("pose.t_no_ang", 1000u);
    }
    return 0;
}

static int on_key_toggle(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (s_deinited) {
        (void)__sync_sub_and_fetch(&s_in_flight, 1u);
        return S5_KEY_PASS;
    }
    int32_t nv = __atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE) ? 0 : 1;
    __atomic_store_n(&s_enabled, nv, __ATOMIC_RELEASE);
    kv_persist_ui_item(1u, nv);
    if (nv) {
        s_want_free_idle = 0u;
        request_async_decode();
        if (s_ui && s_ui->toast) s_ui->toast("pose.t_on", 1000u);
    } else {
        s_want_free_idle = 1u;
        free_idle_heap_if_safe();
        if (s_ui && s_ui->toast) s_ui->toast("pose.t_off", 1000u);
    }
    sync_hud_visibility();
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
    return S5_KEY_CONSUME;
}

static int on_key_next(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (s_deinited || !__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
        (void)__sync_sub_and_fetch(&s_in_flight, 1u);
        return S5_KEY_PASS;
    }
    step_pose(1, 1);
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
    return S5_KEY_CONSUME;
}

static int on_key_prev(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (s_deinited || !__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
        (void)__sync_sub_and_fetch(&s_in_flight, 1u);
        return S5_KEY_PASS;
    }
    step_pose(-1, 1);
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
    return S5_KEY_CONSUME;
}

static int on_key_angle(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (s_deinited || !__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
        (void)__sync_sub_and_fetch(&s_in_flight, 1u);
        return S5_KEY_PASS;
    }
    (void)cycle_angle_in_group(1);
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
    return S5_KEY_CONSUME;
}

static int on_key_mirror(void *ctx, const S5KeyEvent *ev) {
    (void)ctx; (void)ev;
    (void)__sync_add_and_fetch(&s_in_flight, 1u);
    if (s_deinited || !__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
        (void)__sync_sub_and_fetch(&s_in_flight, 1u);
        return S5_KEY_PASS;
    }
    s_mirror = s_mirror ? 0 : 1;
    __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
    kv_persist_ui_item(13u, s_mirror);
    if (s_ui && s_ui->toast) {
        s_ui->toast(s_mirror ? "pose.t_mir_on" : "pose.t_mir_off", 1000u);
    }
    (void)__sync_sub_and_fetch(&s_in_flight, 1u);
    return S5_KEY_CONSUME;
}

/* ========================= Declarative UI Callbacks ========================= */

static int32_t ui_get_i32(void *ctx) { return *(int32_t *)ctx; }

static void ui_set_enable(void *ctx, int32_t v) {
    (void)ctx;
    int32_t nv = v ? 1 : 0;
    __atomic_store_n(&s_enabled, nv, __ATOMIC_RELEASE);
    if (!s_boot_ready) return;
    kv_persist_ui_item(1u, nv);
    if (nv) {
        s_want_free_idle = 0u;
        schedule_async_step((s_loaded_pack != s_pack_idx) ? 2u : 3u, 0u);
        sync_hud_visibility();
    } else {
        uint8_t was_vis = s_hud_vis_cur;
        s_want_free_idle = 1u;
        sync_hud_visibility();
        /* If HUD was already hidden (e.g. static Playback/Menu screen), nudge 1 EGL swap so
         * pose_hook_egl_swap destroys s_vg_img promptly instead of waiting on a 0 fps screen. */
        if (!was_vis && __atomic_load_n(&s_vg_img, __ATOMIC_ACQUIRE) != 0u &&
            s_ui && s_ui->fw_commit_ui) {
            s_ui->fw_commit_ui();
        }
        free_idle_heap_if_safe();
    }
}

static void ui_set_pack(void *ctx, int32_t v) {
    (void)ctx;
    if (!s_boot_ready) {
        s_pack_idx = (v >= 0 && v <= (int32_t)POSE_MAX_PACKS) ? v : 0;
        return;
    }
    int32_t max_p = (int32_t)s_pack_cnt;
    if (v < 0) v = max_p;
    if (v > max_p) v = 0;
    int changed = (v != s_pack_idx) ? 1 : 0;
    if (changed) {
        s_pack_idx = v;
        s_pose_idx = 0;
    }
    kv_persist_ui_item(2u, s_pack_idx);
    kv_persist_ui_item(4u, s_pose_idx);
    mark_ui_dirty();
    if (s_loaded_pack != s_pack_idx) {
        schedule_async_step(2u, 0u);
    } else if (changed || !s_mask_ready) {
        if (s_enabled) schedule_async_step(3u, 0u);
        else schedule_async_step(2u, 0u); /* disabled state 2 refreshes metadata and frees bundle bytes */
    }
}

static int format_builtin_zh_pack_name(const char *stem, char *buf, uint32_t cap) {
    static const struct { const char *stem; const char *zh; } k_zh_packs[] = {
        { "CUTE",   "清甜少女" },
        { "QUEEN",  "飒爽御姐" },
        { "HFMENG", "汉服萌系" },
        { "HFYA",   "汉服温婉" },
        { "INSN1",  "室内全身" },
        { "INSN2",  "室内半身" },
        { "SPRING", "室外春景" },
        { "SUMMER", "室外夏景" },
        { "WINTER", "室外冬雪" },
        { "BODY1",  "素体线稿A" },
        { "BODY2",  "素体线稿B" },
    };
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_zh_packs) / sizeof(k_zh_packs[0])); ++i) {
        if (p_str_ieq(stem, k_zh_packs[i].stem)) {
            p_strcpy_n(buf, cap, k_zh_packs[i].zh);
            return 1;
        }
    }
    /* MZ301..MZ399 -> "美姿3-01".."美姿3-99" */
    if (p_strlen(stem) == 5u &&
        p_tolower(stem[0]) == 'm' && p_tolower(stem[1]) == 'z' && stem[2] == '3' &&
        stem[3] >= '0' && stem[3] <= '9' && stem[4] >= '0' && stem[4] <= '9') {
        p_strcpy_n(buf, cap, "美姿3-");
        char num[3] = { stem[3], stem[4], '\0' };
        p_strcat_n(buf, cap, num);
        return 1;
    }
    return 0;
}

static void ui_fmt_pack(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (s_pack_idx <= 0 || (uint32_t)(s_pack_idx - 1) >= s_pack_cnt) {
        p_strcpy_n(buf, cap, S5_UI_TR(s_ui, "pose.builtin"));
        return;
    }
    uint32_t idx = (uint32_t)(s_pack_idx - 1);
    if (s_pack_alias[idx][0] != '\0') {
        if (p_strcpy_utf8_n(buf, cap, s_pack_alias[idx])) {
            return;
        }
    }
    if (!s_ui || !s_ui->get_lang || s_ui->get_lang() == S5_LANG_ZH) {
        if (format_builtin_zh_pack_name(s_packs[idx].label, buf, cap)) {
            return;
        }
    }
    p_strcpy_n(buf, cap, s_packs[idx].label);
}

static void ui_set_cat(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 6;
    if (v > 6) v = 0;
    if (!s_boot_ready) {
        s_cat_filter = v;
        return;
    }
    /* Skip categories that have 0 items in the active pack along the step direction
     * instead of snapping back to 0 (All) and trapping the dial/SET button. */
    int32_t step_dir = (v == ((s_cat_filter + 6) % 7)) ? -1 : 1;
    int32_t cand = v;
    for (uint32_t tries = 0u; tries < 7u; ++tries) {
        if (cat_has_items(cand)) break;
        cand = (cand + ((step_dir < 0) ? 6 : 1)) % 7;
    }
    if (cand != s_cat_filter) {
        s_cat_filter = cand;
        s_pose_idx = 0;
        kv_persist_ui_item(4u, 0);
    }
    kv_persist_ui_item(3u, s_cat_filter);
    rebuild_filtered_list();
    request_async_decode();
    sync_hud_visibility();
}

static void ui_set_item(void *ctx, int32_t v) {
    (void)ctx;
    if (!s_boot_ready) {
        s_pose_idx = (v >= 0 && v < (int32_t)POSE_MAX_ITEMS) ? v : 0;
        return;
    }
    if (s_filt_cnt == 0u) {
        s_pose_idx = 0;
        kv_persist_ui_item(4u, 0);
        return;
    }
    int32_t n = (int32_t)s_filt_cnt;
    if (v < 0) v = n - 1;
    if (v >= n) v = 0;
    s_pose_idx = v;
    kv_persist_ui_item(4u, s_pose_idx);
    request_async_decode();
    sync_hud_visibility();
}

static void ui_fmt_item(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    buf[0] = '\0';
    int32_t p_idx = s_pack_idx;
    if (p_idx == 0) {
        uint32_t cnt = (s_meta_pack == 0 && s_filt_cnt > 0u && s_filt_cnt <= POSE_BUILTIN_COUNT)
                     ? s_filt_cnt : POSE_BUILTIN_COUNT;
        int32_t idx = __atomic_load_n(&s_pose_idx, __ATOMIC_ACQUIRE);
        if (idx < 0 || (uint32_t)idx >= cnt) idx = 0;
        uint32_t item_i = (s_meta_pack == 0) ? get_active_item_index() : (uint32_t)idx;
        p_append_u32(buf, cap, (uint32_t)(idx + 1));
        p_strcat_n(buf, cap, "/");
        p_append_u32(buf, cap, cnt);
        static const char *const k_bi_tr[POSE_BUILTIN_COUNT] = {
            "pose.bi_0", "pose.bi_1", "pose.bi_2", "pose.bi_3"
        };
        p_strcat_n(buf, cap, " ");
        p_strcat_n(buf, cap, S5_UI_TR(s_ui, k_bi_tr[item_i % POSE_BUILTIN_COUNT]));
        return;
    }
    if (s_meta_pack != p_idx) {
        /* Async state 2 has not populated metadata for the newly selected SD pack yet:
         * avoid flashing stale built-in slugs (e.g. "bi_full_front") or mismatched totals. */
        p_strcpy_n(buf, cap, "...");
        return;
    }
    uint32_t fcnt = __atomic_load_n(&s_filt_cnt, __ATOMIC_ACQUIRE);
    if (fcnt == 0u || fcnt > POSE_MAX_ITEMS) fcnt = 1u;
    int32_t idx = __atomic_load_n(&s_pose_idx, __ATOMIC_ACQUIRE);
    if (idx < 0 || (uint32_t)idx >= fcnt) idx = 0;
    p_append_u32(buf, cap, (uint32_t)(idx + 1));
    p_strcat_n(buf, cap, "/");
    p_append_u32(buf, cap, fcnt);
    uint32_t item_i = get_active_item_index();
    if (item_i < s_item_cnt) {
        p_strcat_n(buf, cap, " ");
        p_strcat_n(buf, cap, s_items[item_i].name);
    }
}

static void ui_fmt_info(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    buf[0] = '\0';
    if (s_meta_pack != s_pack_idx) {
        p_strcpy_n(buf, cap, "-");
        return;
    }
    uint32_t item_i = get_active_item_index();
    if (item_i < s_item_cnt) {
        p_strcat_n(buf, cap, S5_UI_TR(s_ui, angle_tr_key(s_items[item_i].angle)));
        if (s_items[item_i].flags & POSE_FLAG_PORTRAIT_SRC) {
            p_strcat_n(buf, cap, " [V]");
        }
    } else {
        p_strcpy_n(buf, cap, "-");
    }
}

static void ui_act_next_item(void *ctx) {
    (void)ctx;
    if (s_filt_cnt == 0u) return;
    step_pose(1, 0);
    mark_ui_dirty();
    if (s_ui) s_ui->invalidate();
}

static void ui_act_next_pack(void *ctx) {
    (void)ctx;
    ui_set_pack(ctx, s_pack_idx + 1);
    kv_persist_ui_item(2u, s_pack_idx);
    kv_persist_ui_item(4u, s_pose_idx);
    mark_ui_dirty();
    if (s_ui) s_ui->invalidate();
}

static void ui_act_angle(void *ctx) {
    (void)ctx;
    if (cycle_angle_in_group(1)) {
        mark_ui_dirty();
    }
    if (s_ui) s_ui->invalidate();
}

static void ui_act_rescan(void *ctx) {
    (void)ctx;
    s_want_rescan = 1u;
    schedule_async_step(1u, 0u);
}

static void ui_set_col(void *ctx, int32_t v) {
    (void)ctx;
    s_color = (v >= 0 && v < 4) ? v : (int32_t)POSE_COL_AMBER;
    __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
    if (s_boot_ready) kv_persist_ui_item(10u, s_color);
}

static void ui_set_alp(void *ctx, int32_t v) {
    (void)ctx;
    s_alpha = (v >= 0 && v < 4) ? v : (int32_t)POSE_ALP_60;
    __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
    if (s_boot_ready) kv_persist_ui_item(11u, s_alpha);
}

static void ui_set_out(void *ctx, int32_t v) {
    (void)ctx;
    s_outline = v ? 1 : 0;
    __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
    if (s_boot_ready) kv_persist_ui_item(12u, s_outline);
}

static void ui_set_mir(void *ctx, int32_t v) {
    (void)ctx;
    s_mirror = v ? 1 : 0;
    __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
    if (s_boot_ready) kv_persist_ui_item(13u, s_mirror);
}

static void ui_set_rot(void *ctx, int32_t v) {
    (void)ctx;
    s_rot_mode = (v >= 0 && v < 5) ? v : (int32_t)POSE_ROT_AUTO;
    __atomic_store_n(&s_img_dirty, 1u, __ATOMIC_RELEASE);
    if (s_boot_ready) kv_persist_ui_item(14u, s_rot_mode);
}

static void ui_set_frame(void *ctx, int32_t v) {
    (void)ctx;
    s_frame_mode = (v >= 0 && v <= 2) ? v : 0;
    if (s_boot_ready) kv_persist_ui_item(15u, s_frame_mode);
}

static void ui_set_badge(void *ctx, int32_t v) {
    (void)ctx;
    s_show_badge = v ? 1 : 0;
    if (s_boot_ready) kv_persist_ui_item(20u, s_show_badge);
}

static void ui_fmt_quick(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    p_strcpy_n(buf, cap, S5_UI_TR(s_ui, "pose.quick_v"));
}

/* ========================= Plugin ABI v3 Lifecycle ========================= */

static int pose_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_heap  = (const S5HeapSvc  *)ctx->query_service(S5_SVC_HEAP,  1u);
    s_fs    = (const S5FsSvc    *)ctx->query_service(S5_SVC_FS,    1u);
    s_kv    = (const S5KvSvc    *)ctx->query_service(S5_SVC_KV,    1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    2u);
    s_key   = (const S5KeySvc   *)ctx->query_service(S5_SVC_KEY,   1u);
    if (!s_sys || !s_sched || !s_hook || !s_heap || !s_fs || !s_ui)
        return -1;

    s_deinited = 0u;
    S5_UI_REG_TR(s_ui, k_pose_tr);

    if (s_kv && s_kv->open_self)
        s_kv_h = s_kv->open_self();

    /* Pure-RAM catalog init (< 1 ms, ZERO SD I/O in on_register!) */
    load_builtin_catalog();

    /* Register 3-column Luminol UI tab & items */
    S5UiHandle l1 = s_ui->add_l1_tab("pose.tab", FOURCC_POSE);
    if (l1 < 0) return -2;
    S5UiHandle l2_main  = s_ui->add_l2_tab(l1, "pose.l2_main");
    S5UiHandle l2_style = s_ui->add_l2_tab(l1, "pose.l2_style");
    S5UiHandle l2_ctrl  = s_ui->add_l2_tab(l1, "pose.l2_ctrl");
    if (l2_main < 0 || l2_style < 0 || l2_ctrl < 0) return -3;

    static const char *const k_cat_labels[7] = {
        "pose.cat_all", "pose.cat_full", "pose.cat_half",
        "pose.cat_sit", "pose.cat_cls",  "pose.cat_cpl", "pose.cat_cst"
    };
    static const char *const k_col_labels[4] = {
        "pose.col_amb", "pose.col_wht", "pose.col_grn", "pose.col_cyn"
    };
    static const char *const k_alp_labels[4] = {
        "pose.alp_25", "pose.alp_40", "pose.alp_60", "pose.alp_85"
    };
    static const char *const k_rot_labels[5] = {
        "pose.rot_auto", "pose.rot_0", "pose.rot_90", "pose.rot_180", "pose.rot_270"
    };
    static const char *const k_frm_labels[3] = {
        "pose.frm_32", "pose.frm_169", "pose.frm_43"
    };

    static const S5UiItemSpec it_en = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 1u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "pose.enable", .ctx = &s_enabled,
        .get_val = ui_get_i32, .set_val = ui_set_enable,
    };
    /* int_min=-1 lets a DIAL_L at index 0 deliver -1 to set_val (Core clamps nv to int_min),
     * enabling wrap-around in both directions; SET routes to on_action (next item, wrapping).
     * get_val/format_val always report the normalized 0..n-1 value, and reset-defaults uses
     * the registration-time default_val captured by Core (0), never int_min. */
    static const S5UiItemSpec it_pack = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 2u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.pack",
        .int_min = -1, .int_max = (int32_t)POSE_MAX_PACKS + 1, .int_step = 1, .int_fast_step = 1,
        .ctx = &s_pack_idx, .get_val = ui_get_i32, .set_val = ui_set_pack,
        .format_val = ui_fmt_pack, .on_action = ui_act_next_pack,
    };
    static const S5UiItemSpec it_cat = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 3u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.cat",
        .enum_labels = k_cat_labels, .enum_count = 7u,
        .ctx = &s_cat_filter, .get_val = ui_get_i32, .set_val = ui_set_cat,
    };
    static const S5UiItemSpec it_item = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 4u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON, .label = "pose.item",
        .int_min = -1, .int_max = (int32_t)POSE_MAX_ITEMS, .int_step = 1, .int_fast_step = 1,
        .ctx = &s_pose_idx, .get_val = ui_get_i32, .set_val = ui_set_item,
        .format_val = ui_fmt_item, .on_action = ui_act_next_item,
    };
    static const S5UiItemSpec it_ang = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 5u, .kind = S5_UI_ACTION,
        .label = "pose.angle", .on_action = ui_act_angle,
    };
    static const S5UiItemSpec it_info = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 6u, .kind = S5_UI_INFO,
        .label = "pose.info", .format_val = ui_fmt_info,
    };
    static const S5UiItemSpec it_scan = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 7u, .kind = S5_UI_ACTION,
        .label = "pose.rescan", .on_action = ui_act_rescan,
    };

    static const S5UiItemSpec it_col = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 10u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.color",
        .enum_labels = k_col_labels, .enum_count = 4u,
        .ctx = &s_color, .get_val = ui_get_i32, .set_val = ui_set_col,
    };
    static const S5UiItemSpec it_alp = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 11u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.alpha",
        .enum_labels = k_alp_labels, .enum_count = 4u,
        .ctx = &s_alpha, .get_val = ui_get_i32, .set_val = ui_set_alp,
    };
    static const S5UiItemSpec it_out = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 12u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.outline",
        .ctx = &s_outline, .get_val = ui_get_i32, .set_val = ui_set_out,
    };
    static const S5UiItemSpec it_mir = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 13u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.mirror",
        .ctx = &s_mirror, .get_val = ui_get_i32, .set_val = ui_set_mir,
    };
    static const S5UiItemSpec it_rot = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 14u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.rot",
        .enum_labels = k_rot_labels, .enum_count = 5u,
        .ctx = &s_rot_mode, .get_val = ui_get_i32, .set_val = ui_set_rot,
    };
    static const S5UiItemSpec it_frm = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 15u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.frame",
        .enum_labels = k_frm_labels, .enum_count = 3u,
        .ctx = &s_frame_mode, .get_val = ui_get_i32, .set_val = ui_set_frame,
    };

    static const S5UiItemSpec it_bdg = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 20u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST, .label = "pose.badge",
        .ctx = &s_show_badge, .get_val = ui_get_i32, .set_val = ui_set_badge,
    };
    static const S5UiItemSpec it_qk = {
        .plugin_fourcc = FOURCC_POSE, .item_id = 21u, .kind = S5_UI_INFO,
        .label = "pose.quick", .format_val = ui_fmt_quick,
    };

    if (s_ui->register_item(l2_main,  &it_en)   < 0) return -4;
    if (s_ui->register_item(l2_main,  &it_pack) < 0) return -4;
    if (s_ui->register_item(l2_main,  &it_cat)  < 0) return -4;
    if (s_ui->register_item(l2_main,  &it_item) < 0) return -4;
    if (s_ui->register_item(l2_main,  &it_ang)  < 0) return -4;
    if (s_ui->register_item(l2_main,  &it_info) < 0) return -4;
    if (s_ui->register_item(l2_main,  &it_scan) < 0) return -4;

    if (s_ui->register_item(l2_style, &it_col)  < 0) return -5;
    if (s_ui->register_item(l2_style, &it_alp)  < 0) return -5;
    if (s_ui->register_item(l2_style, &it_out)  < 0) return -5;
    if (s_ui->register_item(l2_style, &it_mir)  < 0) return -5;
    if (s_ui->register_item(l2_style, &it_rot)  < 0) return -5;
    if (s_ui->register_item(l2_style, &it_frm)  < 0) return -5;

    if (s_ui->register_item(l2_ctrl,  &it_bdg)  < 0) return -6;
    if (s_ui->register_item(l2_ctrl,  &it_qk)   < 0) return -6;

    /* Register passive OpenVG HUD BEFORE installing EGL hooks/timers */
    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_POSE,
        .on_render     = pose_hud_render,
    };
    s_hud_h = s_ui->register_hud(&hud_spec);
    if (s_hud_h < 0) return -7;

    /* Chain onto eglTerminate (Sleep) & eglDestroyContext (mode switch) so DMP slot-0 handle
     * recycling never causes VG_BAD_HANDLE_ERROR or collides with stock OSD VGImages, and onto
     * eglSwapBuffers so disable cleanup runs even with menu open / in Playback. */
    if (s_hook->hook_inline(VA_EGL_TERMINATE, (void *)pose_hook_egl_terminate,
                            &s_hk_egl_term, (void **)&s_next_egl_term) != S5_HOOK_OK) {
        return -8;
    }
    if (s_hook->hook_inline(VA_EGL_DESTROY_CONTEXT, (void *)pose_hook_egl_destroy_ctx,
                            &s_hk_egl_dctx, (void **)&s_next_egl_dctx) != S5_HOOK_OK) {
        return -9;
    }
    if (s_hook->hook_inline(VA_EGL_SWAP_BUFFERS, (void *)pose_hook_egl_swap,
                            &s_hk_egl_swap, (void **)&s_next_egl_swap) != S5_HOOK_OK) {
        return -10;
    }

    /* Register 5 rebindable Live View physical key actions */
    if (s_key && s_key->register_action) {
        static const S5KeyActionSpec k_acts[5] = {
            {
                .plugin_fourcc = FOURCC_POSE, .action_id = POSE_ACT_TOGGLE,
                .label = "pose.act_tgl", .default_key_id = 0u,
                .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_PRESS,
                .on_action = on_key_toggle,
            },
            {
                .plugin_fourcc = FOURCC_POSE, .action_id = POSE_ACT_NEXT,
                .label = "pose.act_nxt", .default_key_id = 0u,
                .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_PRESS,
                .on_action = on_key_next,
            },
            {
                .plugin_fourcc = FOURCC_POSE, .action_id = POSE_ACT_PREV,
                .label = "pose.act_prv", .default_key_id = 0u,
                .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_PRESS,
                .on_action = on_key_prev,
            },
            {
                .plugin_fourcc = FOURCC_POSE, .action_id = POSE_ACT_ANGLE,
                .label = "pose.act_ang", .default_key_id = 0u,
                .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_PRESS,
                .on_action = on_key_angle,
            },
            {
                .plugin_fourcc = FOURCC_POSE, .action_id = POSE_ACT_MIRROR,
                .label = "pose.act_mir", .default_key_id = 0u,
                .scope_mask = S5_KEY_SCOPE_LIVEVIEW, .ev_mask = S5_KEY_EV_PRESS,
                .on_action = on_key_mirror,
            },
        };
        for (uint32_t i = 0u; i < 5u; ++i) {
            s_act_h[i] = s_key->register_action(&k_acts[i]);
        }
    }

    if (s_sched->add_timer) {
        s_timer_h = s_sched->add_timer(100u, pose_timer_cb, 0);
    }

    S5_SYS_LOG(s_sys, "[pose] registered\n");
    return 0;
}

static void pose_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    s_boot_ready = 1u;
    if (s_deinited) return;
    /* Defer SD pack scan -> load -> decode in chunked low-priority steps */
    schedule_async_step(1u, 0u);
}

static void pose_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinited       = 1u;
    s_async_state    = 0u;
    s_job_queued     = 0u;
    s_want_free_idle = 0u;
    __asm__ volatile("dmb sy" ::: "memory");
    /* Never call set_hud_visible() here: it forces ui_commit_now()/s5_fw_commit_ui(), which is
     * forbidden after SD unmount (POWER_OFF) and unnecessary on UNLOAD (Core already ran
     * s5_ui_rollback_owner() before invoking on_deinit). Pure RAM flag update only. */
    s_hud_vis_cur = 0u;
    if (reason == S5_DEINIT_POWER_OFF) {
        /* Fast pure-RAM shutdown only: NEVER sleep, call hook_remove, VG destroy, or heap free */
        s_hk_egl_term = S5_HOOK_INVALID_ID;
        s_hk_egl_dctx = S5_HOOK_INVALID_ID;
        s_hk_egl_swap = S5_HOOK_INVALID_ID;
        for (uint32_t i = 0u; i < POSE_MAX_RETIRE; ++i) {
            s_retire[i].img = 0u; s_retire[i].dpy = 0u; s_retire[i].ctx = 0u; s_retire[i].epoch = 0u;
        }
        s_retire_cnt  = 0u;
        s_vg_img      = 0u;
        s_vg_dpy      = 0u;
        s_vg_ctx      = 0u;
        s_vg_epoch    = 0u;
        return;
    }
    /* S5_DEINIT_UNLOAD: detach EGL hooks first (Core's s5_hook_remove_owner may already have
     * removed them; hook_remove on an inactive ID safely returns ERR_INVAL), then drain any
     * in-flight render/job/hook callback before freeing heap. */
    if (s_hook && s_hook->hook_remove) {
        if (s_hk_egl_term != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_hk_egl_term);
            s_hk_egl_term = S5_HOOK_INVALID_ID;
        }
        if (s_hk_egl_dctx != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_hk_egl_dctx);
            s_hk_egl_dctx = S5_HOOK_INVALID_ID;
        }
        if (s_hk_egl_swap != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_hk_egl_swap);
            s_hk_egl_swap = S5_HOOK_INVALID_ID;
        }
    }
    s_timer_h = S5_SCHED_INVALID_HANDLE;
    s_hud_h   = S5_UI_INVALID_HANDLE;
    for (uint32_t w = 0u;
         (__atomic_load_n(&s_in_flight, __ATOMIC_ACQUIRE) != 0u ||
          __atomic_load_n(&s_buf_gate, __ATOMIC_ACQUIRE) != 0u) && w < 200u;
         ++w) {
        if (s_sys && s_sys->yield_ms) s_sys->yield_ms(1u);
    }
    if (__atomic_load_n(&s_in_flight, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&s_buf_gate, __ATOMIC_ACQUIRE) == 0u) {
        release_gpu_and_heap(1);
    }
}

static const S5PluginDesc g_pose_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "pose",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = pose_on_register,
    .on_config_ready = pose_on_config_ready,
    .on_deinit       = pose_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_pose_desc;
}
