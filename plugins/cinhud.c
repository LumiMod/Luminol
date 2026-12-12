/* Cinema Recording HUD & Telemetry Status Bar Plugin: cinhud.s5p (strict FAT32 8.3)
 *
 * Migrated from fixed-firmware-v2 hud_wfm.c onto Luminol's OpenVG HUD & Native FDL
 * Vector Font framework (0 firmware hooks of its own — rides Core's eglSwapBuffers HUD pass):
 *
 *   1. Cinema Red Recording Frame (录制红框):
 *        - Bright crimson 6px perimeter around active viewport whenever 0x0B3939D8 == 1.
 *   2. Multi-Aspect Cinema Guides (电影画幅辅助线):
 *        - OFF / 2.39:1 / 9:16 / 2.39+9:16 Dual / 16:9 / 4:5 with 1px drop-shadow.
 *   3. Translucent Smoked-Glass Telemetry Status Bar (遥测状态栏, TOP or BOTTOM):
 *        - Estimated Battery % (discharge-curve estimate from the pack voltage,
 *          EMA-smoothed) + Exact Battery Voltage (0x062A9200, 10 mV/count)
 *          + Battery/Grip Temp (0x062A9226/30)
 *        - Exact 3-Channel Overheat-Governing NTC Table-B Thermistors:
 *            S = Main/CMOS PCB (ADC ch2 @ 0x08C9A3FC, Warn 75.8C / Off 76.7C)
 *            B = Body/Chassis max (ADC ch30 @ 0x08C9A42C & ch29 @ 0x08C9A42A, Warn 56.0C)
 *          plus flashing/solid red HOT banner whenever stock HeatWarn latches!
 *        - Live REC MM:SS elapsed timer (RTOS 1ms tick @ 0x08AB6394) when recording,
 *          or compact standby active feature badges (WFM / VSC / LUT).
 *   4. Clean Context Gating:
 *        - Auto-hides in Luminol Panel, Stock Menu, Q-Menu, Dialogs, Blackout, Playback,
 *          and (by default, configurable) in Photo standby (0x0B397588 bit 2 == 0).
 *
 * ZERO libc/heap, ZERO OpenVG handle leaks, stack <= 512 B.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_CHUD                 0x44554843u /* "CHUD" */

/* Verified MC801 V2.90 Live View / Sensor / Overheat / Recording RAM addresses */
#define VA_VA_MODE_U8               0x08AA0CA7u /* 1=Rec/LV, 2=Playback */
#define VA_OSD_STATE_BASE           0x0B392E90u
#define VA_OSD_SCREEN_ID            0x0B392E98u /* 0x1001=LiveView, 0x3001=Playback */
#define VA_OSD_MOVIE_REC            0x0B3939D8u /* u8: 1=actively recording movie */
#define VA_OSD_VIDEO_MODE_U8        0x0B397588u /* u8: bit 2 (0x04) = video dial / movie C1-C3 */
#define VA_OSD_HEAT_WARN_U8         0x0B39A5C5u
#define VA_RTOS_TICK_MS             0x08AB6394u /* u32: 1ms monotonic RTOS tick */
#define VA_AVIO_WFM_TYPE            0x08A9D564u /* u32: 0=OFF, 1=WFM, 2=VSC */
#define VA_VIDEO_CUR_QID_U16        0x08CC2038u /* u16: active video QID (written @ 0x066B49C6) */
#define VA_VIDEO_MOV_QID_U16        0x08CC5534u /* u16: primary MOV QID fallback (0x066B4930) */
#define VA_LUT_SLOT_U8              0x08CC576Au
#define VA_VA_LCD_EN_U8             0x08CC576Bu

#define VA_BATT_ADC_U16             0x062A9200u /* u16: raw 10-bit SAR ADC (0..1023) body battery */
#define VA_AC_DC_ADC_U16            0x062A9218u /* u16: raw 10-bit SAR ADC (>963 => AC/DC coupler) */
#define VA_GRIP_BATT_ADC_U16        0x062A922Cu /* u16: raw 10-bit SAR ADC (0..1023) grip battery */
#define VA_TEMP_MAIN_K_U16          0x062A9222u /* u16: Main/CMOS Kelvin fallback */
#define VA_TEMP_BATT_K_U16          0x062A9226u /* u16: Body battery Kelvin */
#define VA_TEMP_GRIP_K_U16          0x062A9230u /* u16: Grip battery Kelvin */
#define VA_TEMP_MAIN_ADC_U16        0x08C9A3FCu /* u16: Overheat ch 2 (Main/CMOS) */
#define VA_TEMP_BODY1_ADC_U16       0x08C9A42Cu /* u16: Overheat ch 30 (Body #1) */
#define VA_TEMP_BODY2_ADC_U16       0x08C9A42Au /* u16: Overheat ch 29 (Body #2) */
#define VA_TEMP_MAIN_IIR_U16        0x08A9EB7Au /* u16: 4-tap IIR fallback */
#define VA_TEMP_BODY1_AVG_U16       0x08AA7DDCu /* u16: 8-sample avg fallback */
#define VA_HEAT_WARN_FLAG_U8        0x08CC84C5u
#define VA_HEAT_ENG_FLAGS_U16       0x08AA7A6Eu /* 0x070=Warn, 0x007=PowerOff */

#define ASPECT_OFF                  0
#define ASPECT_239                  1
#define ASPECT_916                  2
#define ASPECT_DUAL                 3
#define ASPECT_169                  4
#define ASPECT_45                   5
#define ASPECT_COUNT                6u

#define TELEM_OFF                   0
#define TELEM_TOP                   1
#define TELEM_BOTTOM                2
#define TELEM_COUNT                 3u

#define GATE_VIDEO_ONLY             0
#define GATE_ALL_MODES              1
#define GATE_COUNT                  2u

/* RGBA8 colors (0xRRGGBBAA) */
#define RGBA_REC_RED                0xF21919F2u
#define RGBA_REC_PILL               0xD11F1FADu
#define RGBA_PILL_BG                0x060A0E78u /* Smoked glass ~47% */
#define RGBA_PILL_BD                0xA6B8CC66u /* Hairline glass border */
#define RGBA_PILL_HOT_BD            0xF22E2ED1u
#define RGBA_DIV                    0xA6B8CC59u
#define RGBA_GUIDE_W                0xF2F2F2CCu
#define RGBA_GUIDE_C                0x33E6F2CCu
#define RGBA_GUIDE_A                0xF2BF33CCu
#define RGBA_SHADOW                 0x00000080u
#define RGBA_DOT_GREEN              0x3CE07AFFu
#define RGBA_DOT_AMBER              0xF0AD14FFu
#define RGBA_DOT_RED                0xF53B3BFFu
#define RGBA_DOT_MUTED              0x8A919CFFu

typedef struct {
    uint16_t lo;
    uint16_t hi;
    int16_t  slope;
    int16_t  off;
} NtcSeg;

/* Exact stock Panasonic DC-S5 NTC Table B (0x06F48D84 / 0x0642BC84) */
static const NtcSeg k_ntc_table_b[8] = {
    {   0u,  104u, -600, 427 },
    { 104u,  269u, -227, 388 },
    { 269u,  364u, -126, 362 },
    { 364u,  457u, -108, 354 },
    { 457u,  579u,  -98, 348 },
    { 579u,  703u,  -97, 347 },
    { 703u,  856u, -111, 356 },
    { 856u, 1023u, -247, 475 },
};

typedef struct {
    int32_t main_c;
    int32_t body_c;
    int32_t batt_c;
    uint8_t main_ok;
    uint8_t body_ok;
    uint8_t batt_ok;
    uint8_t heat_warn;
} ThermalInfo;

static const S5SysSvc   *s_sys        = 0;
static const S5SchedSvc *s_sched      = 0;
static const S5UiSvc    *s_ui         = 0;
static S5UiHandle        s_hud_handle = S5_UI_INVALID_HANDLE;
static S5SchedHandle    s_hb_timer    = S5_SCHED_INVALID_HANDLE;
static int32_t          s_rec_frame   = 1;
static int32_t          s_aspect      = ASPECT_OFF;
static int32_t          s_telem_pos   = TELEM_TOP;
static int32_t          s_gate        = GATE_VIDEO_ONLY;
static uint8_t          s_deinited    = 0u;
static uint8_t          s_rec_was_on  = 0u;
static uint8_t          s_hud_vis_cur = 0u;
static uint32_t         s_rec_t0_ms   = 0u;
static uint32_t         s_last_hb_ms  = 0u;

/* Battery % estimate state: EMA-smoothed pack voltage (10 mV << 4), sampled
 * at most once per second; shown value only rises after a 3% jump. */
static uint8_t          s_batt_have;
static uint32_t         s_batt_last_ms;
static uint32_t         s_batt_ema16;
static int32_t          s_batt_shown = -1;

/* Pack voltage (10 mV) -> percent, descending. Per-cell open-circuit curve x2
 * (4.20 V = 100%, 3.84 V = 50%, 3.69 V = 10%, 3.40 V = 0%). */
static const uint16_t k_batt_mv[]  = { 840, 830, 822, 816, 804, 796, 790, 782, 774, 770, 768,
                                       764, 760, 758, 754, 750, 746, 742, 738, 722, 680 };
static const uint8_t  k_batt_pct[] = { 100,  95,  90,  85,  80,  75,  70,  65,  60,  55,  50,
                                        45,  40,  35,  30,  25,  20,  15,  10,   5,   0 };

static const char *const ASPECT_LABELS[ASPECT_COUNT] = {
    "Off", "2.39:1 CinemaScope", "9:16 Portrait", "2.39 + 9:16", "16:9 Frame", "4:5 Social",
};
static const char *const TELEM_LABELS[TELEM_COUNT] = {
    "Off", "Top (Recommended)", "Bottom",
};
static const char *const GATE_LABELS[GATE_COUNT] = {
    "Video/Rec Only", "Photo+Video Always",
};

static inline uint8_t ch_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static int32_t ch_batt_curve_pct(uint32_t v16) {
    if (v16 >= (uint32_t)k_batt_mv[0] << 4) return 100;
    for (uint32_t i = 1u; i < (sizeof(k_batt_mv) / sizeof(k_batt_mv[0])); ++i) {
        uint32_t lo = (uint32_t)k_batt_mv[i] << 4;
        if (v16 >= lo) {
            uint32_t hi = (uint32_t)k_batt_mv[i - 1u] << 4;
            int32_t p = (int32_t)k_batt_pct[i] +
                (int32_t)(((v16 - lo) * (uint32_t)(k_batt_pct[i - 1u] - k_batt_pct[i]) + (hi - lo) / 2u) / (hi - lo));
            return p;
        }
    }
    return 0;
}

/* Feed the best pack voltage (10 mV) into the % estimator. Samples at most
 * once per second; restarts from the raw value after a 30 s gap. */
static void ch_batt_update(uint32_t raw_10mv) {
    uint32_t t = s5_mmio_rd32(VA_RTOS_TICK_MS);
    if (s_batt_have && (t - s_batt_last_ms) < 1000u) return;
    if (raw_10mv < 500u || raw_10mv > 900u) { s_batt_have = 0u; s_batt_shown = -1; return; }
    if (!s_batt_have || (t - s_batt_last_ms) > 30000u) {
        s_batt_ema16 = raw_10mv << 4;
        s_batt_shown = -1;
    } else {
        int32_t d = (int32_t)(raw_10mv << 4) - (int32_t)s_batt_ema16;
        s_batt_ema16 = (uint32_t)((int32_t)s_batt_ema16 + (d >= 0 ? (d + 7) / 8 : (d - 7) / 8));
    }
    s_batt_have = 1u;
    s_batt_last_ms = t;
    int32_t p = ch_batt_curve_pct(s_batt_ema16);
    if (s_batt_shown < 0 || p < s_batt_shown || p >= s_batt_shown + 3) s_batt_shown = p;
}

static int ch_ntc_b_adc_to_c(uint16_t adc, int32_t *out_c) {
    if (adc < 1u || adc > 1022u)
        return 0;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (k_ntc_table_b[i].lo < adc && adc <= k_ntc_table_b[i].hi) {
            int32_t dK = (((int32_t)adc * (int32_t)k_ntc_table_b[i].slope) / 100) +
                         ((int32_t)k_ntc_table_b[i].off * 10);
            int32_t dC = dK - 2730;
            int32_t c  = (dC >= 0) ? ((dC + 5) / 10) : ((dC - 5) / 10);
            if (c >= -30 && c <= 125) {
                *out_c = c;
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

static void ch_read_thermals(ThermalInfo *out) {
    out->main_c = 0; out->body_c = 0; out->batt_c = 0;
    out->main_ok = 0u; out->body_ok = 0u; out->batt_ok = 0u; out->heat_warn = 0u;

    int32_t tc = 0;
    if (ch_ntc_b_adc_to_c(s5_mmio_rd16(VA_TEMP_MAIN_ADC_U16), &tc)) {
        out->main_c = tc; out->main_ok = 1u;
    } else if (ch_ntc_b_adc_to_c(s5_mmio_rd16(VA_TEMP_MAIN_IIR_U16), &tc)) {
        out->main_c = tc; out->main_ok = 1u;
    } else {
        uint16_t mk = s5_mmio_rd16(VA_TEMP_MAIN_K_U16);
        if (mk >= 243u && mk <= 398u) {
            out->main_c = (int32_t)mk - 273;
            out->main_ok = 1u;
        }
    }

    int32_t b1_c = 0, b2_c = 0;
    int b1_ok = ch_ntc_b_adc_to_c(s5_mmio_rd16(VA_TEMP_BODY1_ADC_U16), &b1_c);
    int b2_ok = ch_ntc_b_adc_to_c(s5_mmio_rd16(VA_TEMP_BODY2_ADC_U16), &b2_c);
    if (b1_ok && b2_ok) {
        out->body_c = (b1_c >= b2_c) ? b1_c : b2_c;
        out->body_ok = 1u;
    } else if (b1_ok) {
        out->body_c = b1_c; out->body_ok = 1u;
    } else if (b2_ok) {
        out->body_c = b2_c; out->body_ok = 1u;
    } else if (ch_ntc_b_adc_to_c(s5_mmio_rd16(VA_TEMP_BODY1_AVG_U16), &tc)) {
        out->body_c = tc; out->body_ok = 1u;
    }

    uint16_t bk = s5_mmio_rd16(VA_TEMP_BATT_K_U16);
    uint16_t gk = s5_mmio_rd16(VA_TEMP_GRIP_K_U16);
    int bk_ok = (bk >= 243u && bk <= 398u) ? 1 : 0;
    int gk_ok = (gk >= 243u && gk <= 398u) ? 1 : 0;
    if (bk_ok && gk_ok) {
        out->batt_c = (int32_t)((bk >= gk) ? bk : gk) - 273;
        out->batt_ok = 1u;
    } else if (bk_ok) {
        out->batt_c = (int32_t)bk - 273; out->batt_ok = 1u;
    } else if (gk_ok) {
        out->batt_c = (int32_t)gk - 273; out->batt_ok = 1u;
    }

    if (ch_rd8(VA_HEAT_WARN_FLAG_U8) != 0u ||
        ch_rd8(VA_OSD_HEAT_WARN_U8) != 0u ||
        (s5_mmio_rd16(VA_HEAT_ENG_FLAGS_U16) & 0x0077u) != 0u) {
        out->heat_warn = 1u;
    }
}

static void ch_put2(char *dst, uint32_t v) {
    dst[0] = (char)('0' + ((v / 10u) % 10u));
    dst[1] = (char)('0' + (v % 10u));
}

static void ch_fmt_temp_c(char *dst, char prefix, int32_t temp_c, int valid) {
    uint32_t p = 0u;
    if (prefix != '\0')
        dst[p++] = prefix;
    if (!valid) {
        dst[p++] = '-'; dst[p++] = '-'; dst[p++] = 'C'; dst[p] = '\0';
        return;
    }
    uint32_t v;
    if (temp_c < 0) {
        dst[p++] = '-';
        v = (uint32_t)(-temp_c);
    } else {
        v = (uint32_t)temp_c;
    }
    if (v >= 100u) dst[p++] = (char)('0' + ((v / 100u) % 10u));
    if (v >= 10u)  dst[p++] = (char)('0' + ((v / 10u) % 10u));
    dst[p++] = (char)('0' + (v % 10u));
    dst[p++] = 'C';
    dst[p] = '\0';
}

static int32_t ch_measure_sub(const char *s) {
    if (!s || !s[0]) return 0;
    int32_t w = (s_ui && s_ui->gfx_measure_text) ? s_ui->gfx_measure_text(1u, s) : 0;
    if (w > 0) return w;
    uint32_t n = 0u;
    while (s[n]) ++n;
    return (int32_t)n * 11;
}

static int ch_is_clean_live_view(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open())
        return 0;
    if (ch_rd8(VA_VA_MODE_U8) == 2u)
        return 0;
    if (s5_mmio_rd16(VA_OSD_SCREEN_ID) != 0x1001u)
        return 0;
    if (ch_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        ch_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        ch_rd8(VA_OSD_STATE_BASE + 2u) != 0u)
        return 0;
    if (s5_mmio_rd16(VA_OSD_STATE_BASE + 4u) != 0u)
        return 0;
    if (ch_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        ch_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u)
        return 0;
    return 1;
}

static int ch_should_draw(int *out_is_rec) {
    int is_rec = (ch_rd8(VA_OSD_MOVIE_REC) == 1u) ? 1 : 0;
    if (out_is_rec) *out_is_rec = is_rec;
    if (s_deinited)
        return 0;
    if (!s_rec_frame && s_aspect == ASPECT_OFF && s_telem_pos == TELEM_OFF)
        return 0;
    if (!ch_is_clean_live_view())
        return 0;
    if (s_gate == GATE_VIDEO_ONLY) {
        int is_vid = ((ch_rd8(VA_OSD_VIDEO_MODE_U8) & 0x04u) != 0u) ? 1 : 0;
        if (!is_vid && !is_rec)
            return 0;
    }
    return 1;
}

/* ========================= OpenVG HUD Renderers ========================= */

static void ch_hline(int32_t x, int32_t y, int32_t w, uint32_t rgba) {
    s_ui->gfx_fill_rrect(x, y + 2, w, 1, 0, RGBA_SHADOW);
    s_ui->gfx_fill_rrect(x, y,     w, 2, 0, rgba);
}

static void ch_vline(int32_t x, int32_t y, int32_t h, uint32_t rgba) {
    s_ui->gfx_fill_rrect(x + 2, y, 1, h, 0, RGBA_SHADOW);
    s_ui->gfx_fill_rrect(x,     y, 2, h, 0, rgba);
}

static void ch_box_outline(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t rgba) {
    if (w < 8 || h < 8) return;
    ch_hline(x, y, w, rgba);
    ch_hline(x, y + h - 2, w, rgba);
    ch_vline(x, y, h, rgba);
    ch_vline(x + w - 2, y, h, rgba);
}

/* Resolve true active live picture rectangle (ax, ay, aw, ah) inside viewport (vw, vh).
 * Does NOT blindly assume 16:9: detects 3:2 Open Gate (0x00ED..0x00F0, 5952x3968/5376x3584),
 * 3:2 Photo mode, 4:3 Anamorphic (0x0045..0x004E, 0x00AE..0x00BB), and 17:9 C4K (4096x2160)
 * from disassembly-verified 03_program QID table (0x070C4BB0 / 0x08AA45E0). */
static void ch_get_active_frame_rect(int32_t vw, int32_t vh, int is_vid, int is_rec,
                                     int32_t *out_x, int32_t *out_y,
                                     int32_t *out_w, int32_t *out_h) {
    int32_t anum = 16;
    int32_t aden = 9;

    if (!is_vid && !is_rec) {
        /* Photo mode (when GATE_ALL_MODES): full-frame 3:2 CMOS (6000x4000) */
        anum = 3;
        aden = 2;
    } else {
        uint16_t qid = s5_mmio_rd16(VA_VIDEO_CUR_QID_U16);
        if (qid == 0u)
            qid = s5_mmio_rd16(VA_VIDEO_MOV_QID_U16);
        qid &= 0x7FFFu;

        if (qid >= 0x00EDu && qid <= 0x00F0u) {
            /* 6K / 5.4K 3:2 Open Gate (5952x3968 / 5376x3584) */
            anum = 3;
            aden = 2;
        } else if ((qid >= 0x0045u && qid <= 0x004Eu) || (qid >= 0x00AEu && qid <= 0x00BBu)) {
            /* 4K-A 4:3 Anamorphic (3328x2496) */
            anum = 4;
            aden = 3;
        } else if (qid == 0x001Bu || (qid >= 0x002Du && qid <= 0x0037u) || qid == 0x005Bu ||
                   (qid >= 0x008Au && qid <= 0x009Au) || qid == 0x00DAu ||
                   qid == 0x00FEu || qid == 0x00FFu) {
            /* C4K 17:9 (4096x2160 = 256:135) */
            anum = 256;
            aden = 135;
        }
    }

    int32_t aw, ah;
    if (vw * aden <= vh * anum) {
        aw = vw;
        ah = (vw * aden) / anum;
    } else {
        ah = vh;
        aw = (vh * anum) / aden;
    }
    if (aw < 64) aw = 64;
    if (ah < 64) ah = 64;
    if (aw > vw) aw = vw;
    if (ah > vh) ah = vh;

    *out_x = (vw - aw) / 2;
    *out_y = (vh - ah) / 2;
    *out_w = aw;
    *out_h = ah;
}

static void ch_render_aspect_guides(int32_t vw, int32_t vh, int32_t mode, int is_vid, int is_rec) {
    if (vw < 64 || vh < 64)
        return;
    if (mode <= ASPECT_OFF || mode >= (int32_t)ASPECT_COUNT)
        return;

    int32_t ax = 0, ay = 0, aw = vw, ah = vh;
    ch_get_active_frame_rect(vw, vh, is_vid, is_rec, &ax, &ay, &aw, &ah);
    if (aw < 64 || ah < 64)
        return;

    if (mode == ASPECT_169) {
        if (aw * 9 <= ah * 16) {
            /* Letterbox 16:9 crop inside taller active frame (e.g. 3:2 Open Gate or 4:3) */
            int32_t h169 = (aw * 9) / 16;
            if (h169 > ah) h169 = ah;
            int32_t y0 = ay + (ah - h169) / 2;
            ch_hline(ax, y0,            aw, RGBA_GUIDE_W);
            ch_hline(ax, y0 + h169 - 2, aw, RGBA_GUIDE_W);
        } else {
            /* Pillarbox 16:9 crop inside wider active frame (e.g. 17:9 C4K) */
            int32_t w169 = (ah * 16) / 9;
            if (w169 > aw) w169 = aw;
            int32_t x0 = ax + (aw - w169) / 2;
            ch_box_outline(x0, ay, w169, ah, RGBA_GUIDE_W);
        }
        return;
    }

    if (mode == ASPECT_239 || mode == ASPECT_DUAL) {
        int32_t h239 = (aw * 100) / 239;
        if (h239 > ah - 4) h239 = ah - 4;
        if (h239 >= 16) {
            int32_t y0 = ay + (ah - h239) / 2;
            int32_t y1 = y0 + h239 - 2;
            uint32_t c = (mode == ASPECT_DUAL) ? RGBA_GUIDE_A : RGBA_GUIDE_W;
            ch_hline(ax, y0, aw, c);
            ch_hline(ax, y1, aw, c);
            ch_vline(ax + 12,      y0,      14, c);
            ch_vline(ax + aw - 14, y0,      14, c);
            ch_vline(ax + 12,      y1 - 12, 14, c);
            ch_vline(ax + aw - 14, y1 - 12, 14, c);
        }
    }

    if (mode == ASPECT_916 || mode == ASPECT_DUAL) {
        int32_t w916 = (ah * 9) / 16;
        if (w916 > aw) w916 = aw;
        int32_t x0 = ax + (aw - w916) / 2;
        uint32_t c = (mode == ASPECT_DUAL) ? RGBA_GUIDE_C : RGBA_GUIDE_W;
        ch_box_outline(x0, ay, w916, ah, c);
    }

    if (mode == ASPECT_45) {
        int32_t w45 = (ah * 4) / 5;
        if (w45 > aw) w45 = aw;
        int32_t x0 = ax + (aw - w45) / 2;
        ch_box_outline(x0, ay, w45, ah, RGBA_GUIDE_W);
    }
}

static __attribute__((noinline)) void ch_render_telemetry_bar(int32_t vw, int32_t vh, int is_vid, int is_rec) {
    if (vw < 64 || vh < 64)
        return;
    /* 1. Power source: AC/DC coupler (0x062A9218 > 963), else max(body, grip) 10-bit SAR ADC (0..1023) */
    uint16_t ac_raw   = s5_mmio_rd16(VA_AC_DC_ADC_U16);
    uint16_t body_raw = s5_mmio_rd16(VA_BATT_ADC_U16);
    uint16_t grip_raw = s5_mmio_rd16(VA_GRIP_BATT_ADC_U16);
    uint16_t batt_raw = body_raw;
    if (grip_raw >= 400u && grip_raw <= 1023u &&
        (batt_raw < 400u || batt_raw > 1023u || grip_raw > batt_raw))
        batt_raw = grip_raw;
    char batt_str[16];
    uint8_t  batt_cid = S5_UI_COL_MUTED;
    uint32_t batt_dot = RGBA_DOT_MUTED;
    if (ac_raw > 963u && ac_raw <= 1023u) {
        batt_str[0] = 'A'; batt_str[1] = 'C'; batt_str[2] = '\0';
        batt_cid = S5_UI_COL_GREEN;
        batt_dot = RGBA_DOT_GREEN;
    } else if (batt_raw >= 400u && batt_raw <= 1023u) {
        ch_batt_update(batt_raw);
        uint32_t volts = batt_raw / 100u;
        uint32_t cvolts = batt_raw % 100u;
        uint32_t p = 0u;
        if (s_batt_shown >= 0) {
            if (s_batt_shown >= 100) {
                batt_str[p++] = '1'; batt_str[p++] = '0'; batt_str[p++] = '0';
            } else if (s_batt_shown >= 10) {
                batt_str[p++] = (char)('0' + (s_batt_shown / 10) % 10);
                batt_str[p++] = (char)('0' + s_batt_shown % 10);
            } else {
                batt_str[p++] = (char)('0' + s_batt_shown % 10);
            }
            batt_str[p++] = '%';
            batt_str[p++] = ' ';
        }
        if (volts >= 10u) batt_str[p++] = (char)('0' + (volts / 10u) % 10u);
        batt_str[p++] = (char)('0' + (volts % 10u));
        batt_str[p++] = '.';
        ch_put2(batt_str + p, cvolts); p += 2u;
        batt_str[p++] = 'V';
        batt_str[p] = '\0';
        if (s_batt_shown >= 30)      { batt_cid = S5_UI_COL_GREEN; batt_dot = RGBA_DOT_GREEN; }
        else if (s_batt_shown >= 15) { batt_cid = S5_UI_COL_AMBER; batt_dot = RGBA_DOT_AMBER; }
        else if (s_batt_shown >= 0)  { batt_cid = S5_UI_COL_RED;   batt_dot = RGBA_DOT_RED; }
        else if (batt_raw >= 710u)   { batt_cid = S5_UI_COL_GREEN; batt_dot = RGBA_DOT_GREEN; }
        else if (batt_raw >= 650u)   { batt_cid = S5_UI_COL_AMBER; batt_dot = RGBA_DOT_AMBER; }
        else                         { batt_cid = S5_UI_COL_RED;   batt_dot = RGBA_DOT_RED; }
    } else {
        batt_str[0] = '-'; batt_str[1] = '-'; batt_str[2] = '.';
        batt_str[3] = '-'; batt_str[4] = 'V'; batt_str[5] = '\0';
    }

    /* 2. Real-time S5 Overheat-Governing Thermistors (S=Main/CMOS, B=Body max) + Battery Temp */
    ThermalInfo th;
    ch_read_thermals(&th);

    char bt_str[8];
    bt_str[0] = '\0';
    uint8_t bt_cid = S5_UI_COL_WHITE;
    if (th.batt_ok) {
        ch_fmt_temp_c(bt_str, '\0', th.batt_c, 1);
        if (th.batt_c >= 50)                        bt_cid = S5_UI_COL_RED;
        else if (th.batt_c >= 42 || th.batt_c <= 0) bt_cid = S5_UI_COL_AMBER;
    }

    char s_str[8], b_str[8];
    ch_fmt_temp_c(s_str, 'S', th.main_c, (int)th.main_ok);
    ch_fmt_temp_c(b_str, 'B', th.body_c, (int)th.body_ok);

    int s_sev = -1, b_sev = -1;
    uint8_t s_cid = S5_UI_COL_MUTED, b_cid = S5_UI_COL_MUTED;
    if (th.main_ok) {
        if (th.main_c >= 72)      { s_sev = 2; s_cid = S5_UI_COL_RED;   }
        else if (th.main_c >= 62) { s_sev = 1; s_cid = S5_UI_COL_AMBER; }
        else                      { s_sev = 0; s_cid = S5_UI_COL_GREEN; }
    }
    if (th.body_ok) {
        if (th.body_c >= 53)      { b_sev = 2; b_cid = S5_UI_COL_RED;   }
        else if (th.body_c >= 46) { b_sev = 1; b_cid = S5_UI_COL_AMBER; }
        else                      { b_sev = 0; b_cid = S5_UI_COL_GREEN; }
    }
    int max_sev = (s_sev >= b_sev) ? s_sev : b_sev;
    uint32_t therm_dot = (max_sev == 2) ? RGBA_DOT_RED :
                         ((max_sev == 1) ? RGBA_DOT_AMBER :
                          ((max_sev == 0) ? RGBA_DOT_GREEN : RGBA_DOT_MUTED));
    int is_hot = (th.heat_warn != 0u) ||
                 (th.main_ok && th.main_c >= 75) ||
                 (th.body_ok && th.body_c >= 55);

    char hot_str[24];
    hot_str[0] = '\0';
    if (is_hot) {
        uint32_t hp = 0u;
        s5_str_append(hot_str, &hp, sizeof(hot_str), "HOT ");
        s5_str_append(hot_str, &hp, sizeof(hot_str), s_str);
        s5_str_append_ch(hot_str, &hp, sizeof(hot_str), ' ');
        s5_str_append(hot_str, &hp, sizeof(hot_str), b_str);
    }

    /* 3. Right status badge: live REC [H:]MM:SS when recording, else active WFM/VSC/LUT badges */
    char badge_str[32];
    badge_str[0] = '\0';
    uint32_t bpos = 0u;
    if (is_rec) {
        uint32_t now_ms = s5_mmio_rd32(VA_RTOS_TICK_MS);
        uint32_t sec = (now_ms - s_rec_t0_ms) / 1000u;
        uint32_t hrs = sec / 3600u;
        uint32_t mins = (sec % 3600u) / 60u;
        uint32_t secs = sec % 60u;
        s5_str_append(badge_str, &bpos, sizeof(badge_str), "REC ");
        if (hrs > 0u) {
            s5_str_append_u32(badge_str, &bpos, sizeof(badge_str), hrs);
            s5_str_append_ch(badge_str, &bpos, sizeof(badge_str), ':');
        }
        if (bpos + 5u < sizeof(badge_str)) {
            ch_put2(badge_str + bpos, mins); bpos += 2u;
            badge_str[bpos++] = ':';
            ch_put2(badge_str + bpos, secs); bpos += 2u;
            badge_str[bpos] = '\0';
        }
    } else {
        uint32_t wfm_t = s5_mmio_rd32(VA_AVIO_WFM_TYPE);
        if (wfm_t == 1u)      s5_str_append(badge_str, &bpos, sizeof(badge_str), "WFM ");
        else if (wfm_t == 2u) s5_str_append(badge_str, &bpos, sizeof(badge_str), "VSC ");
        uint8_t lslot = ch_rd8(VA_LUT_SLOT_U8);
        if (lslot >= 1u && lslot <= 4u && ch_rd8(VA_VA_LCD_EN_U8) != 0u) {
            s5_str_append(badge_str, &bpos, sizeof(badge_str), "LUT");
            s5_str_append_u32(badge_str, &bpos, sizeof(badge_str), lslot);
        }
        if (bpos > 0u && badge_str[bpos - 1u] == ' ')
            badge_str[--bpos] = '\0';
    }

    int32_t batt_w = ch_measure_sub(batt_str);
    int32_t bt_w   = ch_measure_sub(bt_str);
    int32_t s_w    = ch_measure_sub(s_str);
    int32_t b_w    = ch_measure_sub(b_str);
    int32_t hot_w  = ch_measure_sub(hot_str);
    int32_t bdg_w  = ch_measure_sub(badge_str);

    int32_t seg1_w = 14 + batt_w + (bt_w > 0 ? (8 + bt_w) : 0);
    int32_t seg2_w = is_hot ? (hot_w + 16) : (14 + s_w + 8 + b_w);
    int32_t seg3_w = (bdg_w > 0) ? (is_rec ? (bdg_w + 16) : bdg_w) : 0;

    int32_t bar_w = 14 + seg1_w + 21 + seg2_w;
    if (bdg_w > 0)
        bar_w += (is_hot && is_rec) ? (10 + seg3_w) : (21 + seg3_w);
    bar_w += 14;
    if (bar_w > vw - 24) bar_w = vw - 24;

    /* Centered inside the real active picture frame (handles 3:2 Open Gate, 4:3, 16:9, 17:9) */
    int32_t ax = 0, ay = 0, aw = vw, ah = vh;
    ch_get_active_frame_rect(vw, vh, is_vid, is_rec, &ax, &ay, &aw, &ah);

    int32_t bar_h = 32;
    if (bar_w > vw - 16) bar_w = vw - 16;
    int32_t bar_x = ax + (aw - bar_w) / 2;
    if (bar_x < 8) bar_x = 8;
    if (bar_x + bar_w > vw - 8) bar_x = vw - 8 - bar_w;
    int32_t bar_y = (s_telem_pos == TELEM_BOTTOM)
                    ? (ay + ah - bar_h - 8)
                    : (ay + 8);
    if (bar_y < 8) bar_y = 8;
    if (bar_y + bar_h > vh - 8) bar_y = vh - 8 - bar_h;

    uint32_t bd_col = is_hot ? RGBA_PILL_HOT_BD : RGBA_PILL_BD;
    s_ui->gfx_fill_rrect(bar_x, bar_y, bar_w, bar_h, 6, RGBA_PILL_BG);
    s_ui->gfx_fill_rrect(bar_x - 1, bar_y - 1, bar_w + 2, 1, 0, bd_col);
    s_ui->gfx_fill_rrect(bar_x - 1, bar_y + bar_h, bar_w + 2, 1, 0, bd_col);
    s_ui->gfx_fill_rrect(bar_x - 1, bar_y, 1, bar_h, 0, bd_col);
    s_ui->gfx_fill_rrect(bar_x + bar_w, bar_y, 1, bar_h, 0, bd_col);

    int32_t cx = bar_x + 14;
    int32_t ty = bar_y + 7;
    int32_t max_x = bar_x + bar_w - 8;

    /* Segment 1: Battery */
    if (cx + 14 + batt_w <= max_x) {
        s_ui->gfx_fill_rrect(cx, bar_y + 11, 8, 10, 2, batt_dot);
        cx += 14;
        s_ui->gfx_draw_text(cx, ty, 1u, batt_cid, batt_str);
        cx += batt_w;
        if (bt_w > 0 && cx + 8 + bt_w <= max_x) {
            cx += 8;
            s_ui->gfx_draw_text(cx, ty, 1u, bt_cid, bt_str);
            cx += bt_w;
        }
    }

    /* Divider 1 + Segment 2: Overheat-governing S/B thermistors */
    if (cx + 21 + seg2_w <= max_x) {
        cx += 10;
        s_ui->gfx_fill_rrect(cx, bar_y + 6, 1, 20, 0, RGBA_DIV);
        cx += 11;
        if (is_hot) {
            s_ui->gfx_fill_rrect(cx, bar_y + 3, hot_w + 16, bar_h - 6, 4, RGBA_REC_PILL);
            s_ui->gfx_draw_text(cx + 8, ty, 1u, S5_UI_COL_WHITE, hot_str);
            cx += hot_w + 16;
        } else {
            s_ui->gfx_fill_rrect(cx, bar_y + 11, 8, 10, 2, therm_dot);
            cx += 14;
            s_ui->gfx_draw_text(cx, ty, 1u, s_cid, s_str);
            cx += s_w + 8;
            s_ui->gfx_draw_text(cx, ty, 1u, b_cid, b_str);
            cx += b_w;
        }
    }

    /* Segment 3: REC timer or standby badges */
    if (bdg_w > 0) {
        int32_t gap = (is_hot && is_rec) ? 10 : 21;
        if (cx + gap + seg3_w <= max_x) {
            if (is_hot && is_rec) {
                cx += 10;
            } else {
                cx += 10;
                s_ui->gfx_fill_rrect(cx, bar_y + 6, 1, 20, 0, RGBA_DIV);
                cx += 11;
            }
            if (is_rec) {
                s_ui->gfx_fill_rrect(cx, bar_y + 3, bdg_w + 16, bar_h - 6, 4, RGBA_REC_PILL);
                s_ui->gfx_draw_text(cx + 8, ty, 1u, S5_UI_COL_WHITE, badge_str);
            } else {
                s_ui->gfx_draw_text(cx, ty, 1u, S5_UI_COL_CYAN, badge_str);
            }
        }
    }
}

static void ch_render_rec_frame(int32_t vw, int32_t vh) {
    if (vw < 64 || vh < 64)
        return;
    const int32_t t = 6;
    s_ui->gfx_fill_rrect(0,      0,      vw, t,          0, RGBA_REC_RED);
    s_ui->gfx_fill_rrect(0,      vh - t, vw, t,          0, RGBA_REC_RED);
    s_ui->gfx_fill_rrect(0,      t,      t,  vh - t * 2, 0, RGBA_REC_RED);
    s_ui->gfx_fill_rrect(vw - t, t,      t,  vh - t * 2, 0, RGBA_REC_RED);
}

static void ch_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (!s_ui || !s_ui->gfx_fill_rrect || !s_ui->gfx_draw_text)
        return;
    if (vp_w < 64 || vp_h < 64)
        return;

    int is_rec = 0;
    if (ch_rd8(VA_OSD_MOVIE_REC) == 1u) {
        if (!s_rec_was_on) {
            s_rec_was_on = 1u;
            s_rec_t0_ms  = s5_mmio_rd32(VA_RTOS_TICK_MS);
        }
    } else if (s_rec_was_on) {
        s_rec_was_on = 0u;
    }

    if (!ch_should_draw(&is_rec))
        return;

    int is_vid = ((ch_rd8(VA_OSD_VIDEO_MODE_U8) & 0x04u) != 0u) ? 1 : 0;
    if (s_aspect != ASPECT_OFF)
        ch_render_aspect_guides(vp_w, vp_h, s_aspect, is_vid, is_rec);
    if (s_telem_pos != TELEM_OFF)
        ch_render_telemetry_bar(vp_w, vp_h, is_vid, is_rec);
    if (s_rec_frame && is_rec)
        ch_render_rec_frame(vp_w, vp_h);
}

/* ========================= Lifecycle & UI Callbacks ========================= */

static int ch_want_hud_visible(void) {
    if (s_deinited)
        return 0;
    if (!s_rec_frame && s_aspect == ASPECT_OFF && s_telem_pos == TELEM_OFF)
        return 0;
    /* Pause 2 Hz periodic GPU redraws while idle in Photo standby (0 px drawn)
     * whenever our s5_sched timer is active to wake HUD back up on mode/REC change. */
    if (s_hb_timer != S5_SCHED_INVALID_HANDLE && s_gate == GATE_VIDEO_ONLY) {
        int is_vid = ((ch_rd8(VA_OSD_VIDEO_MODE_U8) & 0x04u) != 0u) ? 1 : 0;
        int is_rec = (ch_rd8(VA_OSD_MOVIE_REC) == 1u) ? 1 : 0;
        if (!is_vid && !is_rec)
            return 0;
    }
    return 1;
}

static void ch_sync_hud_vis(void) {
    if (!s_ui || s_hud_handle < 0) return;
    int want = ch_want_hud_visible();
    s_hud_vis_cur = (uint8_t)want;
    (void)s_ui->set_hud_visible(s_hud_handle, want);
    if (s_ui->is_open && s_ui->is_open())
        s_ui->invalidate();
}

/* Unified s5_sched periodic timer (50 ms): toggles HUD active state purely on Photo<->Video/REC
 * transitions (~5 Hz visibility sync, 0 GPU wakeups in idle Photo standby!). */
static void ch_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx;
    if (s_deinited || !s_ui || s_hud_handle < 0)
        return;
    if (now_ms == 0u)
        now_ms = s5_mmio_rd32(VA_RTOS_TICK_MS);
    /* Always track REC rising edge promptly so starting REC while a menu is open
     * captures the true start time without lagging until menu exit. */
    if (ch_rd8(VA_OSD_MOVIE_REC) == 1u) {
        if (!s_rec_was_on) {
            s_rec_was_on = 1u;
            s_rec_t0_ms  = now_ms;
        }
    } else if (s_rec_was_on) {
        s_rec_was_on = 0u;
    }
    if (s_last_hb_ms == 0u || now_ms == 0u || (now_ms - s_last_hb_ms) >= 200u) {
        s_last_hb_ms = now_ms;
        int want = ch_want_hud_visible();
        if ((uint8_t)want != s_hud_vis_cur) {
            s_hud_vis_cur = (uint8_t)want;
            (void)s_ui->set_hud_visible(s_hud_handle, want);
        }
    }
}

static void ch_on_deinit(void) {
    s_deinited = 1u;
    s5_dmb_sy();
    if (s_sched && s_sched->del_timer && s_hb_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s_sched->del_timer(s_hb_timer);
        s_hb_timer = S5_SCHED_INVALID_HANDLE;
    }
}

static int32_t ch_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void ch_set_toggle(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    ch_sync_hud_vis();
}

static void ch_set_aspect(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v >= (int32_t)ASPECT_COUNT) v = (int32_t)(ASPECT_COUNT - 1u);
    *(int32_t *)ctx = v;
    ch_sync_hud_vis();
}

static void ch_set_telem(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v >= (int32_t)TELEM_COUNT) v = (int32_t)(TELEM_COUNT - 1u);
    *(int32_t *)ctx = v;
    ch_sync_hud_vis();
}

static void ch_set_gate(void *ctx, int32_t v) {
    *(int32_t *)ctx = (v != 0) ? GATE_ALL_MODES : GATE_VIDEO_ONLY;
    ch_sync_hud_vis();
}

static void ch_fmt_live_sensors(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    uint16_t batt = s5_mmio_rd16(VA_BATT_ADC_U16);
    uint16_t grip = s5_mmio_rd16(VA_GRIP_BATT_ADC_U16);
    uint16_t best = batt;
    if (grip >= 400u && grip <= 1023u &&
        (best < 400u || best > 1023u || grip > best)) {
        best = grip;
    }
    if (best >= 400u && best <= 1200u) {
        ch_batt_update(best);
        if (s_batt_shown >= 0) {
            s5_str_append(buf, &pos, cap, "~");
            s5_str_append_u32(buf, &pos, cap, (uint32_t)s_batt_shown);
            s5_str_append(buf, &pos, cap, "% ");
        }
        s5_str_append_u32(buf, &pos, cap, best / 100u);
        s5_str_append_ch(buf, &pos, cap, '.');
        uint32_t cv = best % 100u;
        if (cv < 10u) s5_str_append_ch(buf, &pos, cap, '0');
        s5_str_append_u32(buf, &pos, cap, cv);
        s5_str_append(buf, &pos, cap, "V | ");
    } else {
        s5_str_append(buf, &pos, cap, "--.-V | ");
    }

    ThermalInfo th;
    ch_read_thermals(&th);
    char s_str[8], b_str[8];
    ch_fmt_temp_c(s_str, 'S', th.main_c, (int)th.main_ok);
    ch_fmt_temp_c(b_str, 'B', th.body_c, (int)th.body_ok);
    s5_str_append(buf, &pos, cap, s_str);
    s5_str_append_ch(buf, &pos, cap, ' ');
    s5_str_append(buf, &pos, cap, b_str);
    if (th.batt_ok) {
        char bt[8];
        ch_fmt_temp_c(bt, ' ', th.batt_c, 1);
        s5_str_append(buf, &pos, cap, bt);
    }
}

static void ch_fmt_heat_state(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    ThermalInfo th;
    ch_read_thermals(&th);
    int is_hot = (th.heat_warn != 0u) ||
                 (th.main_ok && th.main_c >= 75) ||
                 (th.body_ok && th.body_c >= 55);
    if (is_hot) {
        s5_str_append(buf, &pos, cap, "Overheat Warning (HOT)");
    } else if ((th.main_ok && th.main_c >= 62) || (th.body_ok && th.body_c >= 46)) {
        s5_str_append(buf, &pos, cap, "Warm (Watch Cooling)");
    } else {
        s5_str_append(buf, &pos, cap, "Temp Normal");
    }
}

static int ch_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    if (!s_sys || !s_ui)
        return -1;
    s_rec_frame   = 1;
    s_aspect      = ASPECT_OFF;
    s_telem_pos   = TELEM_TOP;
    s_gate        = GATE_VIDEO_ONLY;
    s_deinited    = 0u;
    s_rec_was_on  = 0u;
    s_hud_vis_cur = 0u;
    s_rec_t0_ms   = 0u;
    s_last_hb_ms  = 0u;
    s_batt_have   = 0u;
    s_batt_last_ms = 0u;
    s_batt_ema16  = 0u;
    s_batt_shown  = -1;
    s_hb_timer    = S5_SCHED_INVALID_HANDLE;
    s_hud_handle  = S5_UI_INVALID_HANDLE;

    /* Unified s5_sched periodic timer (0 firmware hooks of our own!) */
    if (s_sched && s_sched->add_timer)
        s_hb_timer = s_sched->add_timer(50u, ch_timer_cb, 0);

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_CHUD,
        .name          = "Cinema HUD & StatusBar",
        .refresh_ms    = 500u, /* 2 Hz live telemetry & REC timer (paused in idle Photo standby) */
        .ctx           = 0,
        .on_render     = ch_hud_render,
        .on_key        = 0,
    };
    s_hud_handle = s_ui->register_hud(&hud_spec);
    if (s_hud_handle >= 0) {
        int want = ch_want_hud_visible();
        s_hud_vis_cur = (uint8_t)want;
        (void)s_ui->set_hud_visible(s_hud_handle, want);
    }

    S5UiHandle l1 = s_ui->add_l1_tab("Rec HUD", FOURCC_CHUD);
    if (l1 < 0) {
        ch_on_deinit();
        return -10;
    }

    static const S5UiItemSpec items[6] = {
        {
            .plugin_fourcc = FOURCC_CHUD, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Recording Red Frame",
            .ctx = &s_rec_frame, .get_val = ch_get_i32, .set_val = ch_set_toggle,
        },
        {
            .plugin_fourcc = FOURCC_CHUD, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Cinema Aspect Guides",
            .enum_labels = ASPECT_LABELS, .enum_count = ASPECT_COUNT,
            .ctx = &s_aspect, .get_val = ch_get_i32, .set_val = ch_set_aspect,
        },
        {
            .plugin_fourcc = FOURCC_CHUD, .item_id = 3u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Telemetry Status Bar",
            .enum_labels = TELEM_LABELS, .enum_count = TELEM_COUNT,
            .ctx = &s_telem_pos, .get_val = ch_get_i32, .set_val = ch_set_telem,
        },
        {
            .plugin_fourcc = FOURCC_CHUD, .item_id = 4u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "HUD Active Scene",
            .enum_labels = GATE_LABELS, .enum_count = GATE_COUNT,
            .ctx = &s_gate, .get_val = ch_get_i32, .set_val = ch_set_gate,
        },
        {
            .plugin_fourcc = FOURCC_CHUD, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "Live Voltage & Temp",
            .format_val = ch_fmt_live_sensors,
        },
        {
            .plugin_fourcc = FOURCC_CHUD, .item_id = 6u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "Overheat Monitor Status",
            .format_val = ch_fmt_heat_state,
        },
    };
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) {
            ch_on_deinit();
            return -11;
        }
    }

    s_sys->trace_push('H');
    s_sys->log_str("[cinhud] recording HUD + telemetry status bar plugin ready\n");
    return 0;
}

static void ch_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    ch_on_deinit();
}

static const S5PluginDesc g_ch_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "cinhud",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = ch_on_register,
    .on_config_ready = 0,
    .on_deinit       = ch_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_ch_desc;
}
