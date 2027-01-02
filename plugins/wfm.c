/* Hardware Waveform Monitor & Vectorscope Plugin: wfm.s5p (strict FAT32 8.3)
 *
 * Drives Panasonic Lumix DC-S5 (MC801 V2.90) Venus Engine's built-in hardware
 * Waveform Monitor & Vectorscope overlay (shared silicon with S1H, hidden by
 * stock S5 menus) with ZERO CPU pixel work and ZERO NAND/SMC raw patching:
 *
 *   1. Chained BL hook at 05_postboot1 @ 0x0727BEC2 (sole caller of 0x0733E5C8):
 *        - Stock 0x0733E5C8 -> 0x07300CC8 -> AVIO_SetWfm(0,0,0,0,0) forces the
 *          hardware scope off on every OSD frame because S5 hides the S1H flag.
 *        - When OFF, forwards straight to stock 0x0733E5C8 (0% overhead).
 *        - When enabled (Waveform / Vectorscope), computes hardware-valid discrete
 *          geometry and calls AVIO_SetWfm @ 0x0678DA82 strictly on Panasonic's
 *          own OSD task (outside OpenVG render locks, change-deduplicated).
 *   2. Exact hardware-validated sizes (03_program @ 0x0658BF22 / 0x0658C12A and
 *      05_postboot1 @ 0x07300CC8) + automatic Rear LCD (960x640) / EVF (1024x768)
 *      adaptation via 0x08A9D664:
 *        - Waveform:    Small 244x132 (EVF 244x198), Medium 488x198, Large 732x264
 *        - Vectorscope: Small 132x132, Medium 264x198 (EVF 264x264 circular), Large 396x264
 *        - 4 corners (BR / BL / TR / TL) placed strictly inside the active 16:9
 *          live picture frame (clear of stock top/bottom exposure bars, >= 8 px margin).
 *   3. Clean context gating & optional OpenVG exterior graticule HUD:
 *        - Auto-hides whenever Luminol panel, Stock Menu, Q-Menu, dialogs, blackout,
 *          or Playback is active, and (by default, configurable) in Photo standby
 *          (0x0B397588 bit 2 == 0 && 0x0B3939D8 == 0).
 *        - Optional 1px exterior perimeter + 25%/50%/75% IRE ticks (Waveform) or
 *          4-edge center crosshair ticks (Vectorscope) via api->ui_register_hud()
 *          with 0 interior fill so the hardware scope shines through 100%.
 *   4. Hot-unload & warm-reboot safe:
 *        - Pure-RAM idempotent register_deinit() teardown (zero RTOS IPC / SD I/O
 *          during dram_sleep); Luminol's Hook Engine atomically restores 0x0727BEC2
 *          byte-for-byte back to stock BL 0x0733E5C8.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_WFM                0x314D4657u /* "WFM1" */

/* Verified MC801 V2.90 03_program.bin & DRAM addresses */
#define VA_AVIO_SET_WFM           0x0678DA82u /* Thumb: void AVIO_SetWfm(type, hPos, vPos, hSize, vSize) */
#define VA_AVIO_WFM_CFG_BL        0x0678DA14u /* BL 0x0658BE58 (WFM_SetConfig, cfg[0x20]=opacity pct) */
#define VA_AVIO_VSC_CFG_BL        0x0678D9ACu /* BL 0x0658C04A (VSC_SetConfig, cfg[0x20]=opacity pct) */
#define AVIO_SET_WFM_PROLOGUE     0x4FFEE92Du /* push.w {r1-r11, lr} */
#define VA_AVIO_WFM_STATE         0x08A9D560u /* +0 u8 mute[2], +4 type, +8 hPos, +0xC vPos, +0x10 hSize, +0x14 vSize */
#define VA_DISP_INFO_TYPE         0x08A9D664u /* u32: 1 = EVF (1024x768), != 1 = Rear LCD (960x640) */
#define VA_VA_MODE_U8             0x08AA0CA7u /* u8: 1 = Rec/LiveView, 2 = Playback */

/* Verified MC801 V2.90 05_postboot1.bin (base 0x07267000) sole WFM callsite & anchors */
#define VA_PB1_WFM_CALLSITE       0x0727BEC2u /* Sole caller of 0x0733E5C8 */
#define PB1_WFM_CALLSITE_STOCK    0xFB81F0C2u /* Thumb-2: bl #0x0733E5C8 */
#define VA_PB1_WFM_STUB           0x0733E5C8u /* Stock per-frame WFM update entry */
#define PB1_WFM_STUB_STOCK        0xF7FEB510u /* push {r4, lr}; bl #0x0733C984 (lo half) */
#define VA_PB1_WFM_DISPATCH       0x07300CC8u /* Stock WFM EVF/LCD size mapper -> AVIO_SetWfm */
#define PB1_WFM_DISPATCH_STOCK    0x47F0E92Du /* push.w {r4-r10, lr} */

/* Verified MC801 V2.90 05_postboot1 Live View / Video-Mode / Recording RAM flags */
#define VA_OSD_STATE_BASE         0x0B392E90u /* +0..+2 menu/overlay, +4 u16 dialog, +0x43/+0x44 blackout */
#define VA_OSD_SCREEN_ID          0x0B392E98u /* u16: 0x1001 = Live View, 0x3001 = Playback */
#define VA_OSD_MOVIE_REC          0x0B3939D8u /* u8: 1 = actively recording movie */
#define VA_OSD_VIDEO_MODE_U8      0x0B397588u /* u8: bit 2 (0x04) = Creative Video / S&Q / Movie C1-C3 */

/* Mode, size, corner, and scene-gate enumerations */
#define WFM_MODE_OFF              0
#define WFM_MODE_WAVEFORM         1
#define WFM_MODE_VECTORSCOPE      2
#define WFM_MODE_COUNT            3u

#define WFM_SZ_SMALL              0
#define WFM_SZ_MED                1
#define WFM_SZ_LARGE              2
#define WFM_SZ_COUNT              3u

#define WFM_POS_BR                0
#define WFM_POS_BL                1
#define WFM_POS_TR                2
#define WFM_POS_TL                3
#define WFM_POS_COUNT             4u

#define WFM_GATE_VIDEO_ONLY       0
#define WFM_GATE_ALL_MODES        1
#define WFM_GATE_COUNT            2u

#define WFM_OPA_50                0
#define WFM_OPA_75                1
#define WFM_OPA_100               2
#define WFM_OPA_COUNT             3u

/* Exterior graticule RGBA8 colors (0xRRGGBBAA; zero interior fill!) */
#define COL_SCOPE_BD              0xBFD9E6A6u /* Cool cyan-white 65% 1px perimeter & minor ticks */
#define COL_IRE_50                0xF2BF33CCu /* Warm amber 80% 50% IRE mid-gray edge ticks */

static const S5TrEntry k_wfm_tr[] = {
    TRANSLATION("wfm.g_all",     S5_LANG_EN, "Photo + Video"),
    TRANSLATION("wfm.g_all",     S5_LANG_ZH, "拍照+视频常显"),
    TRANSLATION("wfm.g_vid",     S5_LANG_EN, "Video / Rec Only"),
    TRANSLATION("wfm.g_vid",     S5_LANG_ZH, "仅视频/录影"),
    TRANSLATION("wfm.gate",      S5_LANG_EN, "Active Modes"),
    TRANSLATION("wfm.gate",      S5_LANG_ZH, "生效场景"),
    TRANSLATION("wfm.graticule", S5_LANG_EN, "Outer Graticule"),
    TRANSLATION("wfm.graticule", S5_LANG_ZH, "外部刻度边框"),
    TRANSLATION("wfm.m_off",     S5_LANG_EN, "Off"),
    TRANSLATION("wfm.m_off",     S5_LANG_ZH, "关闭"),
    TRANSLATION("wfm.m_vsc",     S5_LANG_EN, "Vectorscope"),
    TRANSLATION("wfm.m_vsc",     S5_LANG_ZH, "矢量示波器"),
    TRANSLATION("wfm.m_wfm",     S5_LANG_EN, "Waveform"),
    TRANSLATION("wfm.m_wfm",     S5_LANG_ZH, "亮度波形图"),
    TRANSLATION("wfm.mode",      S5_LANG_EN, "Scope Mode"),
    TRANSLATION("wfm.mode",      S5_LANG_ZH, "示波器模式"),
    TRANSLATION("wfm.op_100",    S5_LANG_EN, "100% (Solid)"),
    TRANSLATION("wfm.op_100",    S5_LANG_ZH, "100% (实心)"),
    TRANSLATION("wfm.op_50",     S5_LANG_EN, "50% (Semi)"),
    TRANSLATION("wfm.op_50",     S5_LANG_ZH, "50% (半透)"),
    TRANSLATION("wfm.op_75",     S5_LANG_EN, "75% (Stock)"),
    TRANSLATION("wfm.op_75",     S5_LANG_ZH, "75% (原厂)"),
    TRANSLATION("wfm.opacity",   S5_LANG_EN, "HW Opacity"),
    TRANSLATION("wfm.opacity",   S5_LANG_ZH, "硬件透明度"),
    TRANSLATION("wfm.pos",       S5_LANG_EN, "Position"),
    TRANSLATION("wfm.pos",       S5_LANG_ZH, "显示位置"),
    TRANSLATION("wfm.pos_bl",    S5_LANG_EN, "Bottom Left"),
    TRANSLATION("wfm.pos_bl",    S5_LANG_ZH, "左下角"),
    TRANSLATION("wfm.pos_br",    S5_LANG_EN, "Bottom Right"),
    TRANSLATION("wfm.pos_br",    S5_LANG_ZH, "右下角"),
    TRANSLATION("wfm.pos_tl",    S5_LANG_EN, "Top Left"),
    TRANSLATION("wfm.pos_tl",    S5_LANG_ZH, "左上角"),
    TRANSLATION("wfm.pos_tr",    S5_LANG_EN, "Top Right"),
    TRANSLATION("wfm.pos_tr",    S5_LANG_ZH, "右上角"),
    TRANSLATION("wfm.size",      S5_LANG_EN, "Scope Size"),
    TRANSLATION("wfm.size",      S5_LANG_ZH, "显示尺寸"),
    TRANSLATION("wfm.st_idle",   S5_LANG_EN, "Standby (Hooked)"),
    TRANSLATION("wfm.st_idle",   S5_LANG_ZH, "待机 (已挂接)"),
    TRANSLATION("wfm.st_wait",   S5_LANG_EN, "Wait PB1("),
    TRANSLATION("wfm.st_wait",   S5_LANG_ZH, "等待PB1("),
    TRANSLATION("wfm.status",    S5_LANG_EN, "HW Status"),
    TRANSLATION("wfm.status",    S5_LANG_ZH, "硬件状态"),
    TRANSLATION("wfm.sync",      S5_LANG_EN, "Sync Hardware"),
    TRANSLATION("wfm.sync",      S5_LANG_ZH, "刷新硬件同步"),
    TRANSLATION("wfm.sz_l",      S5_LANG_EN, "Large"),
    TRANSLATION("wfm.sz_l",      S5_LANG_ZH, "大"),
    TRANSLATION("wfm.sz_m",      S5_LANG_EN, "Medium (Rec.)"),
    TRANSLATION("wfm.sz_m",      S5_LANG_ZH, "中 (推荐)"),
    TRANSLATION("wfm.sz_s",      S5_LANG_EN, "Small"),
    TRANSLATION("wfm.sz_s",      S5_LANG_ZH, "小"),
    TRANSLATION("wfm.t_off",     S5_LANG_EN, "HW Waveform is Off"),
    TRANSLATION("wfm.t_off",     S5_LANG_ZH, "硬件波形图已关闭"),
    TRANSLATION("wfm.t_photo",   S5_LANG_EN, "Synced (Photo mode; switch to Video)"),
    TRANSLATION("wfm.t_photo",   S5_LANG_ZH, "已同步(当前拍照模式，切视频显示)"),
    TRANSLATION("wfm.t_sync",    S5_LANG_EN, "Synced; exit menu to view scope"),
    TRANSLATION("wfm.t_sync",    S5_LANG_ZH, "已同步，退出菜单即显示波形图"),
    TRANSLATION("wfm.t_wait",    S5_LANG_EN, "Waiting for 05_postboot1"),
    TRANSLATION("wfm.t_wait",    S5_LANG_ZH, "等待 05_postboot1 就绪"),
    TRANSLATION("wfm.tab",       S5_LANG_EN, "Waveform"),
    TRANSLATION("wfm.tab",       S5_LANG_ZH, "波形图"),
    TRANSLATION("wfm.top_clear", S5_LANG_EN, "Avoid Top Bar"),
    TRANSLATION("wfm.top_clear", S5_LANG_ZH, "顶部避让状态栏"),
};

typedef void (*pb1_wfm_upd_fn)(void);
typedef void (*avio_set_wfm_fn)(uint32_t type, uint32_t h_pos, uint32_t v_pos, uint32_t h_size, uint32_t v_size);
typedef uint32_t (*avio_set_cfg_fn)(uint32_t ch, uint8_t *cfg);

/* ============================================================================
 * Compact Relocatable Plugin State (.bss < 160 B — zero heap, zero libc)
 * ============================================================================ */
static const S5SysSvc   *s_sys          = 0;
static const S5HookSvc  *s_hook         = 0;
static const S5UiSvc    *s_ui           = 0;
static const S5SchedSvc *s_sched        = 0;
static S5SchedHandle     s_pb1_timer    = S5_SCHED_INVALID_HANDLE;
static S5HookId         s_hk_wfm_upd   = S5_HOOK_INVALID_ID;
static pb1_wfm_upd_fn   s_next_wfm_upd = 0;
static S5HookId         s_hk_wfm_cfg   = S5_HOOK_INVALID_ID;
static avio_set_cfg_fn  s_next_wfm_cfg = 0;
static S5HookId         s_hk_vsc_cfg   = S5_HOOK_INVALID_ID;
static avio_set_cfg_fn  s_next_vsc_cfg = 0;
static S5UiHandle       s_hud_handle   = S5_UI_INVALID_HANDLE;

/* User-configurable settings (persisted in A:\S5_UD_A/B.BIN via unified A/B KV) */
static int32_t          s_wfm_mode     = WFM_MODE_OFF;
static int32_t          s_wfm_size     = WFM_SZ_MED;
static int32_t          s_wfm_pos      = WFM_POS_BR;
static int32_t          s_scope_gate   = WFM_GATE_VIDEO_ONLY;
static int32_t          s_graticule    = 1;
static int32_t          s_opacity      = WFM_OPA_75;
static int32_t          s_top_clear    = 0;

/* Runtime hook & hardware change-detection state */
static uint8_t          s_pb1_hooked   = 0u;
static uint8_t          s_anchors_ok   = 0u; /* 0..4 */
static uint8_t          s_deinited     = 0u;
static uint8_t          s_hw_active    = 0u;
static uint8_t          s_last_valid   = 0u;
static uint8_t          s_opa_dirty    = 0u;
static uint32_t         s_last_type    = 0u;
static uint32_t         s_last_hpos    = 0u;
static uint32_t         s_last_vpos    = 0u;
static uint32_t         s_last_hsize   = 0u;
static uint32_t         s_last_vsize   = 0u;
static uint32_t         s_apply_hits   = 0u;

static const char *const WFM_MODE_LABELS[WFM_MODE_COUNT] = {
    "wfm.m_off", "wfm.m_wfm", "wfm.m_vsc",
};

static const char *const WFM_SIZE_LABELS[WFM_SZ_COUNT] = {
    "wfm.sz_s", "wfm.sz_m", "wfm.sz_l",
};

static const char *const WFM_POS_LABELS[WFM_POS_COUNT] = {
    "wfm.pos_br", "wfm.pos_bl",
    "wfm.pos_tr", "wfm.pos_tl",
};

static const char *const WFM_GATE_LABELS[WFM_GATE_COUNT] = {
    "wfm.g_vid", "wfm.g_all",
};

/* Hardware opacity levels (real-HW verified: reg val 0 / <50% blanks the HW scope completely,
 * leaving only the OpenVG exterior frame; 50%/75%/100% are the 3 visible hardware levels). */
static const char *const WFM_OPA_LABELS[WFM_OPA_COUNT] = {
    "wfm.op_50", "wfm.op_75", "wfm.op_100",
};

static const uint8_t WFM_OPA_PCT[WFM_OPA_COUNT] = { 50u, 75u, 100u };

/* Strict alignment-safe MMIO/RAM accessors (-mno-unaligned-access clean for 2B-aligned Thumb VAs) */
static inline uint8_t wfm_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static inline uint32_t wfm_rd32_hw2(uint32_t va) {
    uint32_t lo = (uint32_t)s5_mmio_rd16(va);
    uint32_t hi = (uint32_t)s5_mmio_rd16(va + 2u);
    return lo | (hi << 16);
}

/* ============================================================================
 * Anchor Verification, Clean Live View Gate & Hardware Geometry Mapper
 * ============================================================================ */

static int wfm_is_thumb_bl(uint32_t va) {
    uint16_t hw1 = s5_mmio_rd16(va);
    uint16_t hw2 = s5_mmio_rd16(va + 2u);
    return ((hw1 & 0xF800u) == 0xF000u && (hw2 & 0xD000u) == 0xD000u) ? 1 : 0;
}

static uint8_t wfm_verify_anchors(void) {
    uint8_t ok = 0u;
    if (wfm_rd32_hw2(VA_AVIO_SET_WFM)     == AVIO_SET_WFM_PROLOGUE)  ok++;
    if (wfm_rd32_hw2(VA_PB1_WFM_STUB)     == PB1_WFM_STUB_STOCK)     ok++;
    if (wfm_rd32_hw2(VA_PB1_WFM_DISPATCH) == PB1_WFM_DISPATCH_STOCK) ok++;
    if (s_pb1_hooked || wfm_rd32_hw2(VA_PB1_WFM_CALLSITE) == PB1_WFM_CALLSITE_STOCK ||
        wfm_is_thumb_bl(VA_PB1_WFM_CALLSITE))
        ok++;
    s_anchors_ok = ok;
    return ok;
}

static int wfm_is_clean_live_view(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open())
        return 0;
    if (wfm_rd8(VA_VA_MODE_U8) == 2u)
        return 0; /* Playback mode */
    if (s5_mmio_rd16(VA_OSD_SCREEN_ID) != 0x1001u)
        return 0; /* Not normal Live View screen (e.g. Playback 0x3001) */
    if (wfm_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        wfm_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        wfm_rd8(VA_OSD_STATE_BASE + 2u) != 0u)
        return 0; /* Stock Menu / Q-Menu / overlay open */
    if (s5_mmio_rd16(VA_OSD_STATE_BASE + 4u) != 0u)
        return 0; /* Dialog / popup open */
    if (wfm_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        wfm_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u)
        return 0; /* Blackout / modal curtain active */
    return 1;
}

static int wfm_should_show(void) {
    if (s_deinited)
        return 0;
    if (s_wfm_mode != WFM_MODE_WAVEFORM && s_wfm_mode != WFM_MODE_VECTORSCOPE)
        return 0;
    if (!wfm_is_clean_live_view())
        return 0;
    if (s_scope_gate == WFM_GATE_VIDEO_ONLY) {
        int is_vid = ((wfm_rd8(VA_OSD_VIDEO_MODE_U8) & 0x04u) != 0u) ? 1 : 0;
        int is_rec = (wfm_rd8(VA_OSD_MOVIE_REC) == 1u) ? 1 : 0;
        if (!is_vid && !is_rec)
            return 0;
    }
    return 1;
}

static void wfm_compute_rect(int32_t mode, int32_t sz, int32_t pos,
                             uint32_t disp_w, uint32_t disp_h, int is_evf,
                             uint32_t *out_hpos, uint32_t *out_vpos,
                             uint32_t *out_hsize, uint32_t *out_vsize) {
    if (disp_w < 320u || disp_w > 1920u) disp_w = is_evf ? 1024u : 960u;
    if (disp_h < 240u || disp_h > 1200u) disp_h = is_evf ? 768u : 640u;

    uint32_t w = 488u;
    uint32_t h = 198u;
    if (mode == WFM_MODE_WAVEFORM) {
        /* Hardware-valid discrete Waveform sizes (03_program @ 0x0658BF22 & 05_postboot1 @ 0x07300CC8) */
        if (sz == WFM_SZ_SMALL) {
            w = 244u;
            h = is_evf ? 198u : 132u;
        } else if (sz == WFM_SZ_LARGE) {
            w = 732u;
            h = 264u;
        } else {
            w = 488u;
            h = 198u;
        }
    } else {
        /* Hardware-valid discrete Vectorscope sizes (03_program @ 0x0658C12A & 05_postboot1 @ 0x07300D3C):
         * Medium uses Panasonic's exact circular ratio 264x198 on LCD / 264x264 on EVF! */
        if (sz == WFM_SZ_SMALL) {
            w = 132u;
            h = 132u;
        } else if (sz == WFM_SZ_LARGE) {
            w = 396u;
            h = 264u;
        } else {
            w = 264u;
            h = is_evf ? 264u : 198u;
        }
    }

    /* Place strictly inside the centered 16:9 live picture region (clear of stock top/bottom bars) */
    uint32_t vid_h = (disp_w * 9u) / 16u;
    if (vid_h > disp_h) vid_h = disp_h;
    uint32_t vid_y0  = (disp_h - vid_h) / 2u;
    uint32_t bot_bar = disp_h - (vid_y0 + vid_h);

    uint32_t mx     = 24u;
    uint32_t my_top = vid_y0 + (s_top_clear ? 48u : 8u);
    uint32_t my_bot = bot_bar + 8u;

    uint32_t hp   = mx;
    uint32_t vp_y = my_top;
    uint32_t p    = (uint32_t)pos & 3u;
    if (p == (uint32_t)WFM_POS_BR || p == (uint32_t)WFM_POS_TR)
        hp = (disp_w > w + mx) ? (disp_w - w - mx) : 8u;
    if (p == (uint32_t)WFM_POS_BR || p == (uint32_t)WFM_POS_BL)
        vp_y = (disp_h > h + my_bot) ? (disp_h - h - my_bot) : 8u;

    /* Strict hardware coordinate clamping (0x0658BFC8 requires >= 8 px margins) */
    if (hp < 8u) hp = 8u;
    if (vp_y < 8u) vp_y = 8u;
    if (hp + w + 8u > disp_w) hp = (disp_w > w + 8u) ? (disp_w - w - 8u) : 8u;
    if (vp_y + h + 8u > disp_h) vp_y = (disp_h > h + 8u) ? (disp_h - h - 8u) : 8u;

    *out_hpos  = hp;
    *out_vpos  = vp_y;
    *out_hsize = w;
    *out_vsize = h;
}

/* ============================================================================
 * Chained BL Hook on 05_postboot1 @ 0x0727BEC2 (Sole Caller of 0x0733E5C8)
 * ============================================================================ */

static void wfm_hook_osd_update(void) {
    if (s_deinited || (s_wfm_mode == WFM_MODE_OFF && !s_hw_active)) {
        if (s_next_wfm_upd)
            s_next_wfm_upd();
        return;
    }

    uint32_t eff_type = wfm_should_show() ? (uint32_t)s_wfm_mode : 0u;
    uint32_t hp = 0u, vp_y = 0u, hs = 0u, vs = 0u;

    if (eff_type != 0u) {
        int is_evf = (s5_mmio_rd32(VA_DISP_INFO_TYPE) == 1u) ? 1 : 0;
        uint32_t disp_w = is_evf ? 1024u : 960u;
        uint32_t disp_h = is_evf ? 768u : 640u;
        wfm_compute_rect(s_wfm_mode, s_wfm_size, s_wfm_pos, disp_w, disp_h, is_evf,
                         &hp, &vp_y, &hs, &vs);
    }

    uint32_t hw_cur_type = s5_mmio_rd32(VA_AVIO_WFM_STATE + 4u);
    int opa_reapply = (eff_type != 0u && s_opa_dirty != 0u) ? 1 : 0;
    int changed = (!s_last_valid) ||
                  opa_reapply ||
                  (eff_type != s_last_type) ||
                  (eff_type != hw_cur_type) ||
                  (eff_type != 0u && (hp != s_last_hpos || vp_y != s_last_vpos ||
                                      hs != s_last_hsize || vs != s_last_vsize));

    if (changed) {
        avio_set_wfm_fn p_set_wfm = (avio_set_wfm_fn)(uintptr_t)(VA_AVIO_SET_WFM | 1u);
        /* Disassembly-proven (AVIO_SetWfm @ 0x0678DA82, 0x0678DA98..0x0678DAF6):
         * AVIO_SetWfm compares all 5 params against [0x08A9D564..+0x14] and skips
         * calling 0x0678D93E (WFM/VSC_SetConfig) when identical. Pulse type=0 first
         * whenever opacity changed while hw_cur_type == eff_type! */
        if (opa_reapply && hw_cur_type == eff_type)
            p_set_wfm(0u, 0u, 0u, 0u, 0u);
        p_set_wfm(eff_type, hp, vp_y, hs, vs);
        if (eff_type != 0u)
            s_opa_dirty = 0u;
        s_last_valid = 1u;
        s_last_type  = eff_type;
        s_last_hpos  = hp;
        s_last_vpos  = vp_y;
        s_last_hsize = hs;
        s_last_vsize = vs;
        s_hw_active  = (uint8_t)eff_type;
        s_apply_hits++;
    }

    /* When user disabled WFM and hardware is now cleanly off, return control to stock path */
    if (s_wfm_mode == WFM_MODE_OFF && s_hw_active == 0u && s_next_wfm_upd)
        s_next_wfm_upd();
}

static void wfm_ensure_pb1_hook(void) {
    if (!s_hook || s_deinited) return;

    /* Detect if 05_postboot1 DMA reload overwrote our BL back to stock and self-heal */
    if (s_pb1_hooked && wfm_rd32_hw2(VA_PB1_WFM_CALLSITE) == PB1_WFM_CALLSITE_STOCK) {
        if (s_hk_wfm_upd != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_hk_wfm_upd);
            s_hk_wfm_upd   = S5_HOOK_INVALID_ID;
            s_next_wfm_upd = 0;
        }
        s_pb1_hooked = 0u;
        s_hw_active  = 0u;
        s_last_valid = 0u;
    }

    if (wfm_verify_anchors() != 4u) return;

    if (!s_pb1_hooked && s_hk_wfm_upd == S5_HOOK_INVALID_ID) {
        if (s_hook->hook_bl(VA_PB1_WFM_CALLSITE, (void *)wfm_hook_osd_update,
                            &s_hk_wfm_upd, (void **)&s_next_wfm_upd) == S5_HOOK_OK) {
            s_pb1_hooked = 1u;
            s_last_valid = 0u;
            S5_SYS_LOG(s_sys, "[wfm] 05_postboot1 WFM hook active @ 0x0727BEC2\n");
        }
    }
}

static void wfm_pb1_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx; (void)now_ms;
    if (s_deinited) return;
    if (!s_pb1_hooked || wfm_rd32_hw2(VA_PB1_WFM_CALLSITE) == PB1_WFM_CALLSITE_STOCK)
        wfm_ensure_pb1_hook();
}

/* ============================================================================
 * Optional Exterior OpenVG Graticule & IRE/Crosshair Ticks HUD
 * ============================================================================ */

static void wfm_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (!s_ui || s_deinited)
        return;

    /* Pure read-only OpenVG render pass (PB1 lazy-load / DMA-reload self-heal runs on
     * uiTSK via s_pb1_timer, never patching I-cache inside eglSwapBuffers!). */
    if (!s_pb1_hooked || !s_hw_active || !s_graticule || !s_ui->gfx_fill_rrect)
        return;
    if (!wfm_should_show())
        return;

    /* Reuse the exact hardware-dispatched rect so HDMI / 1024x768 surfaces never misalign */
    if (!s_last_valid || s_last_type != (uint32_t)s_wfm_mode ||
        s_last_hsize == 0u || s_last_vsize == 0u)
        return;

    int32_t x = (int32_t)s_last_hpos;
    int32_t y = (int32_t)s_last_vpos;
    int32_t w = (int32_t)s_last_hsize;
    int32_t h = (int32_t)s_last_vsize;
    if (x < 1 || y < 1 || x + w + 1 > vp_w || y + h + 1 > vp_h)
        return;

    /* 1px exterior perimeter strictly outside (x, y, w, h) — 0 interior pixels obscured */
    s_ui->gfx_fill_rrect(x - 1, y - 1, w + 2, 1, 0, COL_SCOPE_BD);
    s_ui->gfx_fill_rrect(x - 1, y + h, w + 2, 1, 0, COL_SCOPE_BD);
    s_ui->gfx_fill_rrect(x - 1, y,     1,     h, 0, COL_SCOPE_BD);
    s_ui->gfx_fill_rrect(x + w, y,     1,     h, 0, COL_SCOPE_BD);

    if (s_wfm_mode == WFM_MODE_WAVEFORM) {
        /* 25% / 50% / 75% IRE edge ticks */
        int32_t y50 = y + (h / 2);
        int32_t y25 = y + ((h * 3) / 4);
        int32_t y75 = y + (h / 4);
        s_ui->gfx_fill_rrect(x,         y50, 8, 1, 0, COL_IRE_50);
        s_ui->gfx_fill_rrect(x + w - 8, y50, 8, 1, 0, COL_IRE_50);
        s_ui->gfx_fill_rrect(x,         y25, 5, 1, 0, COL_SCOPE_BD);
        s_ui->gfx_fill_rrect(x + w - 5, y25, 5, 1, 0, COL_SCOPE_BD);
        s_ui->gfx_fill_rrect(x,         y75, 5, 1, 0, COL_SCOPE_BD);
        s_ui->gfx_fill_rrect(x + w - 5, y75, 5, 1, 0, COL_SCOPE_BD);
    } else if (s_wfm_mode == WFM_MODE_VECTORSCOPE) {
        /* 4-edge center crosshair ticks */
        int32_t cx = x + (w / 2);
        int32_t cy = y + (h / 2);
        s_ui->gfx_fill_rrect(cx,        y,         1, 7, 0, COL_SCOPE_BD);
        s_ui->gfx_fill_rrect(cx,        y + h - 7, 1, 7, 0, COL_SCOPE_BD);
        s_ui->gfx_fill_rrect(x,         cy,        7, 1, 0, COL_SCOPE_BD);
        s_ui->gfx_fill_rrect(x + w - 7, cy,        7, 1, 0, COL_SCOPE_BD);
    }
}

/* ============================================================================
 * Chained BL Hooks on 0x0678DA14 (WFM) & 0x0678D9AC (VSC) for HW Opacity
 * ============================================================================ */

static uint32_t wfm_bl_set_wfm_cfg(uint32_t ch, uint8_t *cfg) {
    if (!s_deinited && s_wfm_mode != WFM_MODE_OFF && cfg &&
        s_opacity >= 0 && s_opacity < (int32_t)WFM_OPA_COUNT)
        cfg[0x20] = WFM_OPA_PCT[s_opacity];
    return s_next_wfm_cfg ? s_next_wfm_cfg(ch, cfg) : 0u;
}

static uint32_t wfm_bl_set_vsc_cfg(uint32_t ch, uint8_t *cfg) {
    if (!s_deinited && s_wfm_mode != WFM_MODE_OFF && cfg &&
        s_opacity >= 0 && s_opacity < (int32_t)WFM_OPA_COUNT)
        cfg[0x20] = WFM_OPA_PCT[s_opacity];
    return s_next_vsc_cfg ? s_next_vsc_cfg(ch, cfg) : 0u;
}

/* ============================================================================
 * Pure-RAM Lifecycle Teardown (DevLink Hot-Unload & Warm-Reboot dram_sleep)
 * ============================================================================ */

static void wfm_on_deinit(int allow_yield) {
    /* Pure-RAM idempotent teardown: ZERO RTOS IPC / SD I/O (safe inside dram_sleep!).
     * On S5_DEINIT_UNLOAD, Core already removed all plugin hooks BEFORE on_deinit;
     * on S5_DEINIT_POWER_OFF, Core runs s5_hook_remove_all_poweroff() right afterwards.
     * Clear local hook IDs only so we never remove reallocated hook IDs! */
    s_deinited   = 1u;
    s_wfm_mode   = WFM_MODE_OFF;
    s_hw_active  = 0u;
    s_last_valid = 0u;
    s_opa_dirty  = 0u;
    s_last_type  = 0u;
    s5_dmb_sy();

    s_pb1_timer    = S5_SCHED_INVALID_HANDLE;
    s_hk_wfm_upd   = S5_HOOK_INVALID_ID;
    s_next_wfm_upd = 0;
    s_pb1_hooked   = 0u;
    s_hk_wfm_cfg   = S5_HOOK_INVALID_ID;
    s_next_wfm_cfg = 0;
    s_hk_vsc_cfg   = S5_HOOK_INVALID_ID;
    s_next_vsc_cfg = 0;
    if (allow_yield && s_sys && s_sys->yield_ms)
        s_sys->yield_ms(40u);
}

/* ============================================================================
 * Luminol Declarative UI Callbacks
 * ============================================================================ */

static void wfm_sync_ui_and_commit(void) {
    s_last_valid = 0u;
    s5_dmb_sy();
    wfm_ensure_pb1_hook();
    if (!s_ui) return;

    int hud_en = (!s_deinited && (!s_pb1_hooked || (s_wfm_mode != WFM_MODE_OFF && s_graticule != 0))) ? 1 : 0;
    if (s_hud_handle >= 0) {
        (void)s_ui->set_hud_visible(s_hud_handle, hud_en);
    } else if (s_ui->fw_commit_ui) {
        s_ui->fw_commit_ui();
    }
    if (s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

static int32_t wfm_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void wfm_set_mode(void *ctx, int32_t v) {
    if (v < WFM_MODE_OFF) v = WFM_MODE_OFF;
    if (v >= (int32_t)WFM_MODE_COUNT) v = (int32_t)(WFM_MODE_COUNT - 1u);
    *(int32_t *)ctx = v;
    wfm_sync_ui_and_commit();
}

static void wfm_set_size(void *ctx, int32_t v) {
    if (v < WFM_SZ_SMALL) v = WFM_SZ_SMALL;
    if (v >= (int32_t)WFM_SZ_COUNT) v = (int32_t)(WFM_SZ_COUNT - 1u);
    *(int32_t *)ctx = v;
    wfm_sync_ui_and_commit();
}

static void wfm_set_pos(void *ctx, int32_t v) {
    if (v < WFM_POS_BR) v = WFM_POS_BR;
    if (v >= (int32_t)WFM_POS_COUNT) v = (int32_t)(WFM_POS_COUNT - 1u);
    *(int32_t *)ctx = v;
    wfm_sync_ui_and_commit();
}

static void wfm_set_gate(void *ctx, int32_t v) {
    *(int32_t *)ctx = (v != 0) ? WFM_GATE_ALL_MODES : WFM_GATE_VIDEO_ONLY;
    wfm_sync_ui_and_commit();
}

static void wfm_set_graticule(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    wfm_sync_ui_and_commit();
}

static void wfm_set_opacity(void *ctx, int32_t v) {
    if (v < WFM_OPA_50) v = WFM_OPA_50;
    if (v >= (int32_t)WFM_OPA_COUNT) v = (int32_t)(WFM_OPA_COUNT - 1u);
    *(int32_t *)ctx = v;
    s_opa_dirty = 1u;
    wfm_sync_ui_and_commit();
}

static void wfm_set_top_clear(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    wfm_sync_ui_and_commit();
}

static void wfm_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    if (!s_pb1_hooked) {
        s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, "wfm.st_wait"));
        s5_str_append_u32(buf, &pos, cap, s_anchors_ok);
        s5_str_append(buf, &pos, cap, "/4)");
        return;
    }

    if (s_wfm_mode == WFM_MODE_OFF) {
        s5_str_append(buf, &pos, cap, S5_UI_TR(s_ui, "wfm.st_idle"));
        return;
    }

    int is_evf = (s5_mmio_rd32(VA_DISP_INFO_TYPE) == 1u) ? 1 : 0;
    uint32_t disp_w = is_evf ? 1024u : 960u;
    uint32_t disp_h = is_evf ? 768u : 640u;
    uint32_t hp = 0u, vp_y = 0u, hs = 0u, vs = 0u;
    wfm_compute_rect(s_wfm_mode, s_wfm_size, s_wfm_pos, disp_w, disp_h, is_evf,
                     &hp, &vp_y, &hs, &vs);

    s5_str_append(buf, &pos, cap, (s_wfm_mode == WFM_MODE_WAVEFORM) ? "WFM " : "VSC ");
    s5_str_append_u32(buf, &pos, cap, hs);
    s5_str_append_ch(buf, &pos, cap, 'x');
    s5_str_append_u32(buf, &pos, cap, vs);
    s5_str_append(buf, &pos, cap, is_evf ? " EVF #" : " LCD #");
    s5_str_append_u32(buf, &pos, cap, s_apply_hits);
}

static void wfm_act_refresh(void *ctx) {
    (void)ctx;
    wfm_sync_ui_and_commit();
    if (!s_ui || !s_ui->toast) return;
    if (!s_pb1_hooked)
        s_ui->toast("wfm.t_wait", 1500u);
    else if (s_wfm_mode == WFM_MODE_OFF)
        s_ui->toast("wfm.t_off", 1500u);
    else if (s_scope_gate == WFM_GATE_VIDEO_ONLY &&
             (wfm_rd8(VA_OSD_VIDEO_MODE_U8) & 0x04u) == 0u &&
             wfm_rd8(VA_OSD_MOVIE_REC) != 1u)
        s_ui->toast("wfm.t_photo", 1800u);
    else
        s_ui->toast("wfm.t_sync", 1500u);
}

/* ============================================================================
 * Plugin Entrypoint (Native ABI v3 Modular Service Binding — Zero S5CoreApi Shim)
 * ============================================================================ */

static int wfm_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_hook  = (const S5HookSvc  *)ctx->query_service(S5_SVC_HOOK,  1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    if (!s_sys || !s_hook || !s_ui ||
        s_ui->struct_size < (uint32_t)(offsetof(S5UiSvc, close) + sizeof(s_ui->close)))
        return -1;

    (void)S5_UI_REG_TR(s_ui, k_wfm_tr);
    s_pb1_timer    = S5_SCHED_INVALID_HANDLE;
    s_wfm_mode     = WFM_MODE_OFF;
    s_wfm_size     = WFM_SZ_MED;
    s_wfm_pos      = WFM_POS_BR;
    s_scope_gate   = WFM_GATE_VIDEO_ONLY;
    s_graticule    = 1;
    s_opacity      = WFM_OPA_75;
    s_top_clear    = 0;
    s_deinited     = 0u;
    s_pb1_hooked   = 0u;
    s_hw_active    = 0u;
    s_last_valid   = 0u;
    s_opa_dirty    = 0u;
    s_last_type    = 0u;
    s_apply_hits   = 0u;
    s_hk_wfm_upd   = S5_HOOK_INVALID_ID;
    s_next_wfm_upd = 0;
    s_hk_wfm_cfg   = S5_HOOK_INVALID_ID;
    s_next_wfm_cfg = 0;
    s_hk_vsc_cfg   = S5_HOOK_INVALID_ID;
    s_next_vsc_cfg = 0;
    s_hud_handle   = S5_UI_INVALID_HANDLE;

    /* 1. Attach chained BL hooks: 05_postboot1 @ 0x0727BEC2 + AVIO opacity callsites */
    wfm_ensure_pb1_hook();
    (void)s_hook->hook_bl(VA_AVIO_WFM_CFG_BL, (void *)wfm_bl_set_wfm_cfg, &s_hk_wfm_cfg, (void **)&s_next_wfm_cfg);
    (void)s_hook->hook_bl(VA_AVIO_VSC_CFG_BL, (void *)wfm_bl_set_vsc_cfg, &s_hk_vsc_cfg, (void **)&s_next_vsc_cfg);
    if (s_sched && s_sched->add_timer)
        s_pb1_timer = s_sched->add_timer(250u, wfm_pb1_timer_cb, 0);

    /* 2. Register passive OpenVG exterior graticule HUD (0% idle wakeups). */
    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_WFM,
        .name          = "WFM Graticule",
        .refresh_ms    = 0u,
        .ctx           = 0,
        .on_render     = wfm_hud_render,
        .on_key        = 0,
    };
    s_hud_handle = s_ui->register_hud(&hud_spec);
    if (s_hud_handle >= 0 && !s_pb1_hooked)
        (void)s_ui->set_hud_visible(s_hud_handle, 1);

    /* 3. Register Luminol L1 tab ("波形图", 9 items; rows 0..4 match baseline order) */
    S5UiHandle l1 = s_ui->add_l1_tab("wfm.tab", FOURCC_WFM);
    if (l1 < 0) {
        if (s_pb1_timer != S5_SCHED_INVALID_HANDLE && s_sched && s_sched->del_timer)
            (void)s_sched->del_timer(s_pb1_timer);
        if (s_hk_wfm_upd != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_wfm_upd);
        if (s_hk_wfm_cfg != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_wfm_cfg);
        if (s_hk_vsc_cfg != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_vsc_cfg);
        wfm_on_deinit(1);
        return -10;
    }

    static const S5UiItemSpec items[9] = {
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "wfm.mode",
            .enum_labels = WFM_MODE_LABELS, .enum_count = WFM_MODE_COUNT,
            .ctx = &s_wfm_mode, .get_val = wfm_get_i32, .set_val = wfm_set_mode,
        },
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "wfm.size",
            .enum_labels = WFM_SIZE_LABELS, .enum_count = WFM_SZ_COUNT,
            .ctx = &s_wfm_size, .get_val = wfm_get_i32, .set_val = wfm_set_size,
        },
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 3u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "wfm.pos",
            .enum_labels = WFM_POS_LABELS, .enum_count = WFM_POS_COUNT,
            .ctx = &s_wfm_pos, .get_val = wfm_get_i32, .set_val = wfm_set_pos,
        },
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 4u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "wfm.gate",
            .enum_labels = WFM_GATE_LABELS, .enum_count = WFM_GATE_COUNT,
            .ctx = &s_scope_gate, .get_val = wfm_get_i32, .set_val = wfm_set_gate,
        },
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 5u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "wfm.graticule",
            .ctx = &s_graticule, .get_val = wfm_get_i32, .set_val = wfm_set_graticule,
        },
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 8u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "wfm.opacity",
            .enum_labels = WFM_OPA_LABELS, .enum_count = WFM_OPA_COUNT,
            .ctx = &s_opacity, .get_val = wfm_get_i32, .set_val = wfm_set_opacity,
        },
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 9u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "wfm.top_clear",
            .ctx = &s_top_clear, .get_val = wfm_get_i32, .set_val = wfm_set_top_clear,
        },
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 6u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "wfm.status",
            .format_val = wfm_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_WFM, .item_id = 7u, .kind = S5_UI_ACTION,
            .label = "wfm.sync",
            .on_action = wfm_act_refresh,
        },
    };

    for (uint32_t i = 0u; i < 9u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) {
            if (s_pb1_timer != S5_SCHED_INVALID_HANDLE && s_sched && s_sched->del_timer)
                (void)s_sched->del_timer(s_pb1_timer);
            if (s_hk_wfm_upd != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_wfm_upd);
            if (s_hk_wfm_cfg != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_wfm_cfg);
            if (s_hk_vsc_cfg != S5_HOOK_INVALID_ID) (void)s_hook->hook_remove(s_hk_vsc_cfg);
            wfm_on_deinit(1);
            return -11;
        }
    }

    s_sys->trace_push('W');
    S5_SYS_LOG(s_sys, "[wfm] Hardware Waveform & Vectorscope plugin ready (0x0727BEC2 -> AVIO_SetWfm)\n");
    return 0;
}

static void wfm_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    wfm_on_deinit(reason == S5_DEINIT_UNLOAD ? 1 : 0);
}

static const S5PluginDesc g_wfm_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "wfm",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = wfm_on_register,
    .on_config_ready = 0,
    .on_deinit       = wfm_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_wfm_desc;
}
