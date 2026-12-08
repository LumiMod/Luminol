/* Manual Dual Native ISO Plugin (AUTO / FORCE LOW / FORCE HIGH): dualiso.s5p (strict FAT32 8.3)
 *
 * Pure volatile RAM implementation — ZERO code patches, ZERO hooks, ZERO NEON/FPU, ZERO SD I/O!
 * Disassembly-verified addresses in stock Lumix DC-S5 (MC801 V2.90) 03_program.bin:
 *   - 0x063029D0 [7:4]: Rec (Still/Movie capture) Dual Native ISO override (read by 0x064B0C68)
 *                       0 = AUTO (stock), 1 = FORCE LOW (LCG), 2 = FORCE HIGH (HCG).
 *   - 0x063029D1 [7:4]: Mon (LiveView/AE/Burst/Video-Preview) override (read by 0x064AE332).
 *   - 0x08B442BA (u8):  Live View / Monitor active IMX410 circuit (0=LCG, 1=HCG),
 *                       written every VSYNC by 0x066F49E2 (from 0x066F4A32 -> 0x064A46AA, hyst=1).
 *                       Note: In Photo mode with Constant Preview OFF, Live View runs independent
 *                       auto-gain (+0.17 EV hysteresis at 0x0630291E=43), so LV circuit can differ
 *                       from dialed Photo Rec ISO!
 *   - 0x08B442E6 (u8):  Rec (Capture/Metering) IMX410 circuit (0=LCG, 1=HCG),
 *                       written by 0x0671245E (from 0x06710B4E -> 0x064A46AA, hyst=0).
 *   - 0x08B442B2 (u16): Live View IMX410 12-bit analog gain register (0..3966, written @ 0x066F49EC).
 *   - 0x0B397588 (u8):  OSD video shooting mode flags (bit 2 = Creative Video / S&Q / Movie C1-C3).
 *   - 0x0B3939D8 (u8):  1 = actively recording movie.
 *
 * Safety & Lifecycle:
 *   - Lock-free 32-bit ARMv7 LDREX/STREX atomic CAS directly on 4B-aligned 0x063029D0,
 *     modifying ONLY bits [7:4] (Rec) and [15:12] (Mon) with mask 0x0000F0F0 so live
 *     firmware low nibbles [3:0]/[11:8] and upper halfword [31:16] are preserved across
 *     all mode switches and dram_sleep.
 *   - Never writes 0x063029D0 while in AUTO unless previously locked; guarantees
 *     unbounded atomic CAS restoration on AUTO / unload / dram_sleep + DCCMVAC clean.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_DISO            0x4F534944u /* "DISO" */

/* ========================= Disassembly-Verified Firmware Addresses ========================= */
#define DISO_ADDR_MODE_WORD    0x063029D0u /* 4B-aligned word covering 0x063029D0..0x063029D3 */
#define DISO_NIBBLE_MASK       0x0000F0F0u /* bits [7:4] (Rec) & [15:12] (Mon) ONLY */
#define DISO_ADDR_REC_MODE_U8  0x063029D0u /* [7:4]: 0=AUTO, 1=LOW, 2=HIGH (Rec / 0x064B0C68) */
#define DISO_ADDR_MON_MODE_U8  0x063029D1u /* [7:4]: 0=AUTO, 1=LOW, 2=HIGH (Mon / 0x064AE332) */
#define DISO_ADDR_LV_CIRC_U8   0x08B442BAu /* Live View (Mon) hardware circuit: 0=LCG, 1=HCG */
#define DISO_ADDR_REC_CIRC_U8  0x08B442E6u /* Capture/Metering (Rec) hardware circuit: 0=LCG, 1=HCG */
#define DISO_ADDR_LV_AG_U16    0x08B442B2u /* Live View IMX410 analog gain reg (0..3966) */

#define VA_VA_MODE_U8          0x08AA0CA7u
#define VA_OSD_STATE_BASE      0x0B392E90u
#define VA_OSD_SCREEN_ID       0x0B392E98u
#define VA_OSD_MOVIE_REC       0x0B3939D8u
#define VA_OSD_VIDEO_MODE_U8   0x0B397588u

#define DISO_MODE_AUTO         0
#define DISO_MODE_LOW          1
#define DISO_MODE_HIGH         2
#define DISO_MODE_COUNT        3u

#define RGBA_PILL_BG           0x060A0E88u
#define RGBA_PILL_BD           0xA6B8CC66u
#define RGBA_GREEN             0x3CE07AFFu
#define RGBA_AMBER             0xF0AD14FFu
#define RGBA_CYAN              0x33E6F2FFu
#define RGBA_RED               0xE83A3AFFu

/* ========================= Compact Plugin State (< 64 B .bss) ========================= */
static const S5CoreApi *s_api            = 0;
static S5UiHandle       s_hud_handle     = S5_UI_INVALID_HANDLE;
static uint8_t          s_deinited       = 0u;

/* Persistent UI settings */
static int32_t          s_diso_mode      = DISO_MODE_AUTO;
static int32_t          s_hud_badge      = 1;

/* Saved original [7:4] & [15:12] nibbles only (restored atomically on AUTO / unload / dram_sleep) */
static uint8_t          s_diso_locked    = 0u;
static uint32_t         s_orig_nibbles   = 0u;

static const char *const DISO_LABELS[DISO_MODE_COUNT] = {
    "自动 (原厂)", "强制低原生 (LOW)", "强制高原生 (HIGH)",
};

/* ========================= Atomic 32-bit LDREX/STREX CAS & Accessors ========================= */

/* Lock-free 32-bit ARMv7 LDREX/STREX CAS on 4B-aligned 0x063029D0:
 * Modifies ONLY bits [7:4] and [15:12] (DISO_NIBBLE_MASK), preserving live firmware
 * low nibbles [3:0]/[11:8] and upper halfword [31:16] atomically without software locks.
 * Guaranteed legal ARMv7 STREX register allocation: Rd(st) != Rt(next) && Rd(st) != Rn(addr). */
static __attribute__((noinline)) uint32_t diso_cas_nibbles(volatile uint32_t *addr, uint32_t nibbles_val) {
    uint32_t old_val, next_val, st;
    uint32_t keep_mask  = ~DISO_NIBBLE_MASK;
    uint32_t masked_val = nibbles_val & DISO_NIBBLE_MASK;
    __asm__ volatile(
        "1:\n\t"
        "ldrex %0, [%3]\n\t"
        "and   %1, %0, %4\n\t"
        "orr   %1, %1, %5\n\t"
        "strex %2, %1, [%3]\n\t"
        "cmp   %2, #0\n\t"
        "bne   1b\n\t"
        "dmb   ish\n\t"
        : "=&r"(old_val), "=&r"(next_val), "=&r"(st)
        : "r"(addr), "r"(keep_mask), "r"(masked_val)
        : "cc", "memory"
    );
    return old_val;
}

static inline uint8_t diso_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static uint32_t diso_strlen(const char *s) {
    uint32_t n = 0u;
    while (s && s[n]) ++n;
    return n;
}

/* ========================= Dual Native ISO RAM Override ========================= */

static void diso_apply_mode(int32_t req_mode) {
    uint8_t mode = (req_mode >= 0 && req_mode < (int32_t)DISO_MODE_COUNT)
                   ? (uint8_t)req_mode : (uint8_t)DISO_MODE_AUTO;
    volatile uint32_t *p_word = (volatile uint32_t *)(uintptr_t)DISO_ADDR_MODE_WORD;

    if (mode == DISO_MODE_AUTO) {
        /* Never touch 0x063029D0 if AUTO was never locked away from stock! */
        if (s_diso_locked) {
            (void)diso_cas_nibbles(p_word, s_orig_nibbles);
            if (s_api && s_api->dcache_clean)
                s_api->dcache_clean(DISO_ADDR_MODE_WORD, 4u);
            s_diso_locked = 0u;
        }
        s_diso_mode = DISO_MODE_AUTO;
        return;
    }

    uint32_t nib = ((uint32_t)(mode & 0x03u) << 4) | ((uint32_t)(mode & 0x03u) << 12);
    uint32_t prev = diso_cas_nibbles(p_word, nib);
    if (!s_diso_locked) {
        s_orig_nibbles = prev & DISO_NIBBLE_MASK;
        s_diso_locked  = 1u;
    }
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean(DISO_ADDR_MODE_WORD, 4u);
    s_diso_mode = (int32_t)mode;
}

static void diso_restore_stock(void) {
    /* Guaranteed pure-RAM unbounded CAS restore on dram_sleep / unload (never gives up
     * on timeout, never touches 0x063029D0 if never locked, preserves live low nibbles!). */
    if (!s_diso_locked)
        return;
    volatile uint32_t *p_word = (volatile uint32_t *)(uintptr_t)DISO_ADDR_MODE_WORD;
    (void)diso_cas_nibbles(p_word, s_orig_nibbles);
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean(DISO_ADDR_MODE_WORD, 4u);
    s_diso_mode   = DISO_MODE_AUTO;
    s_diso_locked = 0u;
}

/* ========================= Live View Corner Badge HUD ========================= */

static int diso_is_clean_live_view(void) {
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) return 0;
    if (diso_rd8(VA_VA_MODE_U8) == 2u) return 0;
    if (s5_mmio_rd16(VA_OSD_SCREEN_ID) != 0x1001u) return 0;
    if (diso_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        diso_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        diso_rd8(VA_OSD_STATE_BASE + 2u) != 0u) return 0;
    if (s5_mmio_rd16(VA_OSD_STATE_BASE + 4u) != 0u) return 0;
    if (diso_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        diso_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u) return 0;
    return 1;
}

static int diso_is_video_or_rec(void) {
    return ((diso_rd8(VA_OSD_VIDEO_MODE_U8) & 0x04u) != 0u ||
            diso_rd8(VA_OSD_MOVIE_REC) == 1u) ? 1 : 0;
}

static void diso_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (s_deinited || !s_api || !s_api->gfx_fill_rrect || !s_api->gfx_draw_text)
        return;
    if (!diso_is_clean_live_view())
        return;
    if (s_hud_badge == 0 && s_diso_mode == DISO_MODE_AUTO)
        return;

    uint8_t lv_circ  = diso_rd8(DISO_ADDR_LV_CIRC_U8)  ? 1u : 0u;
    uint8_t rec_circ = diso_rd8(DISO_ADDR_REC_CIRC_U8) ? 1u : 0u;

    const char *txt = lv_circ ? "HCG" : "LCG";
    uint8_t cid  = lv_circ ? S5_UI_COL_AMBER : S5_UI_COL_GREEN;
    uint32_t acc = lv_circ ? RGBA_AMBER : RGBA_GREEN;

    if (s_diso_mode == DISO_MODE_LOW) {
        if (lv_circ == 0u && rec_circ == 0u) {
            txt = "LOW*";  cid = S5_UI_COL_CYAN;  acc = RGBA_CYAN;
        } else {
            /* Lock requested LOW, but live LV or Rec hardware circuit is still HCG */
            txt = "LOW!H"; cid = S5_UI_COL_RED;   acc = RGBA_RED;
        }
    } else if (s_diso_mode == DISO_MODE_HIGH) {
        if (lv_circ == 1u && rec_circ == 1u) {
            txt = "HIGH*"; cid = S5_UI_COL_AMBER; acc = RGBA_AMBER;
        } else {
            /* Lock requested HIGH, but live LV or Rec hardware circuit is still LCG */
            txt = "HIGH!L"; cid = S5_UI_COL_RED;  acc = RGBA_RED;
        }
    } else if (!diso_is_video_or_rec() && rec_circ != lv_circ) {
        /* Photo standby with Constant Preview OFF: Rec circuit & LV auto-gain circuit differ!
         * Format: <LV_circuit>/R:<Rec_circuit> -> compact "LCG/RH" or "HCG/RL" */
        if (lv_circ == 0u) {
            txt = "LCG/RH"; cid = S5_UI_COL_GREEN; acc = RGBA_GREEN;
        } else {
            txt = "HCG/RL"; cid = S5_UI_COL_AMBER; acc = RGBA_AMBER;
        }
    }

    int32_t vid_h = (vp_w * 9) / 16;
    if (vid_h > vp_h) vid_h = vp_h;
    int32_t vid_y0 = (vp_h - vid_h) / 2;
    int32_t cur_y  = vid_y0 + 8;

    int32_t tw = s_api->gfx_measure_text ? s_api->gfx_measure_text(1u, txt) : 0;
    if (tw <= 0) tw = (int32_t)diso_strlen(txt) * 12;
    int32_t bw = tw + 24;
    int32_t bh = 30;
    int32_t bx = vp_w - bw - 18;

    /* Avoid colliding with active Hardware Waveform/Vectorscope placed at top-right */
    uint32_t wfm_type = s5_mmio_rd32(0x08A9D564u);
    if (wfm_type == 1u || wfm_type == 2u) {
        int32_t wx = (int32_t)s5_mmio_rd32(0x08A9D568u);
        int32_t wy = (int32_t)s5_mmio_rd32(0x08A9D56Cu);
        int32_t ww = (int32_t)s5_mmio_rd32(0x08A9D570u);
        int32_t wh = (int32_t)s5_mmio_rd32(0x08A9D574u);
        if (ww > 0 && wh > 0 &&
            bx < wx + ww && bx + bw > wx &&
            cur_y < wy + wh && cur_y + bh > wy) {
            int32_t below = wy + wh + 8;
            if (below + bh <= vp_h - 12)
                cur_y = below;
            else if (wx - bw - 12 >= 12)
                bx = wx - bw - 12;
        }
    }

    s_api->gfx_fill_rrect(bx, cur_y, bw, bh, 4, RGBA_PILL_BG);
    s_api->gfx_fill_rrect(bx, cur_y, 4, bh, 2, acc);
    s_api->gfx_fill_rrect(bx - 1, cur_y - 1, bw + 2, 1, 0, RGBA_PILL_BD);
    s_api->gfx_fill_rrect(bx - 1, cur_y + bh, bw + 2, 1, 0, RGBA_PILL_BD);
    s_api->gfx_draw_text(bx + 12, cur_y + 6, 1u, cid, txt);
}

/* ========================= Lifecycle & Luminol UI Callbacks ========================= */

static void diso_sync_hud(void) {
    if (!s_api || s_hud_handle < 0) return;
    int vis = (!s_deinited && (s_hud_badge || s_diso_mode != DISO_MODE_AUTO)) ? 1 : 0;
    (void)s_api->ui_set_hud_visible(s_hud_handle, vis);
}

static void diso_on_deinit(void) {
    s_deinited = 1u;
    __asm__ volatile("dmb ish" ::: "memory");
    diso_restore_stock();
}

static int32_t diso_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void diso_set_mode(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v >= (int32_t)DISO_MODE_COUNT) v = (int32_t)(DISO_MODE_COUNT - 1u);
    diso_apply_mode(v);
    diso_sync_hud();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open())
        s_api->ui_invalidate();
}

static void diso_set_badge(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    diso_sync_hud();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open())
        s_api->ui_invalidate();
}

static void diso_fmt_live_telemetry(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';

    uint8_t lv_circ  = diso_rd8(DISO_ADDR_LV_CIRC_U8)  ? 1u : 0u;
    uint8_t rec_circ = diso_rd8(DISO_ADDR_REC_CIRC_U8) ? 1u : 0u;
    uint8_t ov_rec   = (uint8_t)(diso_rd8(DISO_ADDR_REC_MODE_U8) >> 4);
    uint32_t lv_ag   = (uint32_t)s5_mmio_rd16(DISO_ADDR_LV_AG_U16);

    s5_str_append(buf, &pos, cap, "LV:");
    s5_str_append(buf, &pos, cap, lv_circ ? "HCG" : "LCG");
    s5_str_append(buf, &pos, cap, " Rec:");
    s5_str_append(buf, &pos, cap, rec_circ ? "HCG" : "LCG");
    if (ov_rec == 1u)      s5_str_append(buf, &pos, cap, " *L");
    else if (ov_rec == 2u) s5_str_append(buf, &pos, cap, " *H");
    s5_str_append(buf, &pos, cap, " AG:");
    s5_str_append_u32(buf, &pos, cap, lv_ag);
}

/* ========================= Plugin Entrypoint ========================= */

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    s_api            = api;
    s_deinited       = 0u;
    s_diso_mode      = DISO_MODE_AUTO;
    s_hud_badge      = 1;
    s_diso_locked    = 0u;
    s_orig_nibbles   = 0u;
    s_hud_handle     = S5_UI_INVALID_HANDLE;

    if (api->struct_size >= (uint32_t)(offsetof(S5CoreApi, register_deinit) + sizeof(api->register_deinit)) &&
        api->register_deinit) {
        (void)api->register_deinit(diso_on_deinit);
    }

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_DISO,
        .name          = "Dual ISO Badge",
        .refresh_ms    = 500u,
        .ctx           = 0,
        .on_render     = diso_hud_render,
        .on_key        = 0,
    };
    s_hud_handle = api->ui_register_hud(&hud_spec);
    diso_sync_hud();

    S5UiHandle l1 = api->ui_add_l1_tab("双原生ISO", FOURCC_DISO);
    if (l1 < 0) return -10;

    static const S5UiItemSpec items[3] = {
        {
            .plugin_fourcc = FOURCC_DISO, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "双原生ISO锁定",
            .enum_labels = DISO_LABELS, .enum_count = DISO_MODE_COUNT,
            .ctx = &s_diso_mode, .get_val = diso_get_i32, .set_val = diso_set_mode,
        },
        {
            .plugin_fourcc = FOURCC_DISO, .item_id = 2u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 250u,
            .label = "实时电路(LV/Rec)",
            .format_val = diso_fmt_live_telemetry,
        },
        {
            .plugin_fourcc = FOURCC_DISO, .item_id = 3u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "取景器增益角标",
            .ctx = &s_hud_badge, .get_val = diso_get_i32, .set_val = diso_set_badge,
        },
    };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (api->ui_register_item(l1, &items[i]) < 0)
            return -11;
    }

    api->trace_push('D');
    api->log_str("[dualiso] Pure Manual Dual Native ISO plugin ready (Zero-NEON/Zero-FPU)\n");
    return 0;
}
