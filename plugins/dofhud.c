/* DFD focus map plugin: dofhud.s5p (strict FAT32 8.3)
 *
 * A safe, display-only focus visualiser for the DC-S5 / DC-S5D:
 *   - Reads the camera's own 23x15 DFD depth-code map (0x08B317F8).
 *   - Paints a full-frame focus map: red/orange = nearer than the focus
 *     plane, green = focus plane, light/deep blue = farther.
 *   - Cells with no DFD output (0x1F) are left untouched.
 *
 * The DOF scale (bottom bar, NEAR/FAR distances, aperture/focal maths) has
 * been removed. This plugin now does one thing only: the focus map.
 *
 * Safety:
 *   - Pure display layer (ui_register_hud). No encoder, record, SD, NAND,
 *     EEPROM or sensor writes. Nothing is burned into the recorded video.
 *   - Zero firmware hooks, zero libm, no heap allocation.
 *   - 10 Hz refresh, hidden in playback/menu/Luminol panel.
 *
 * Verified MC801 V2.90 addresses:
 *   0x08B317F8  48-byte raw rows x 30, laid out as [0x1F][23 cells x 2B][0x1F].
 *               Rows are stored twice (take even raw rows -> 15 native rows).
 *               Each cell is 0..31; 0x1F = no DFD output.
 *               code = 8 + ~4.5 * log2(object_distance / focus_distance),
 *               so code 8 = current focus plane, <8 nearer, >8 farther.
 *   0x08AA0CA7  u8  live-view / playback mode
 *   0x0B392E90  OSD state block (clean-live-view gate)
 *   0x0B392E98  u16 OSD screen id (0x1001 = live view)
 */

#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"
#include "dofhud_inc/dof_math.h"

#define FOURCC_DOFH                 0x48464F44u /* "DOFH" */

#define VA_VA_MODE_U8               0x08AA0CA7u /* 1=LV/Rec, 2=Playback */
#define VA_OSD_STATE_BASE           0x0B392E90u
#define VA_OSD_SCREEN_ID            0x0B392E98u /* 0x1001=LiveView */

/* DFD depth map (see file header).
 *
 * Each 48-byte row is  [0x1F][cell0 lo][cell0 lo][cell1]...[cell22][0x1F]:
 * one 0x1F guard byte at each end and 23 two-byte cells in between, so a cell
 * starts at row offset 1 + 2*c. Rows are stored twice, hence 15 usable rows.
 * (Reading 24 cells from offset 0 puts the guard in column 0 and shifts every
 * real cell one column to the right - a ~4% horizontal misalignment.)
 *
 * The HUD renders the 23 x 15 grid on a 2x grid (46 x 30). */
#define VA_DFD_MAP_BASE             0x08B317F8u
#define DOF_FMAP_W                  23
#define DOF_FMAP_H                  15
#define DOF_FMAP_STRIDE             48u
#define DOF_FMAP_CELL_OFFSET        1u
#define DOF_FMAP_ANCHOR             8          /* code 8 = current focus plane */
#define DOF_FMAP_INVALID            0x1Fu
#define DOF_FMAP_UP                 2
#define DOF_FMAP_OW                 (DOF_FMAP_W * DOF_FMAP_UP) /* 46 */
#define DOF_FMAP_OH                 (DOF_FMAP_H * DOF_FMAP_UP) /* 30 */
#define DOF_FMAP_MAX_RECTS          260        /* fall back to 3 bands above this */
#define DOF_FMAP_HARD_RECTS         900        /* worst case: skip map this frame */
#define DOF_PIPE_INTERVAL_MS        100u       /* HUD draws every frame, pipeline runs at 10 Hz */
/* Experimental "stable mode": reject a frame whose global median code jumps
 * by more than DOF_GATE_THRESHOLD_Q3 away from the shift predicted by the
 * focus telemetry (4.5*log2(f_prev/f_now) codes per doubling). A second
 * consistent frame confirms the new state (debounce). */
#define DOF_GATE_THRESHOLD_Q3       6          /* 0.75 code (v4) */
#define DOF_GATE_CONFIRM_Q3         8          /* 1.0 code: allow 1-code median jitter between candidate frames */
#define DOF_GATE_FOCAL_TOL_01MM     5u         /* 0.5 mm */
/* Snapshot dedup (stable mode v4): DFD only recomputes on scene-change events,
 * so an unchanged snapshot is one measurement held over many ticks. Skip
 * identical snapshots instead of feeding duplicates into the temporal median;
 * after DOF_DEDUP_FRAMES identical ticks accept once as a new stable state. */
#define DOF_DEDUP_FRAMES            3u
/* Per-cell gate (introduced in stable mode v2; unchanged in v4): a cell whose
 * code differs from its focus-shifted reference by more than 2 codes is held
 * for one frame and only accepted when the next frame agrees (1 code). */
#define DOF_CELL_THR_Q3             16         /* 2.0 codes */
#define DOF_CELL_CONFIRM_Q3         8          /* 1.0 code */
#define DOF_CELL_INVALID            0xFFFFu

/* Lens telemetry, read-only, used only to derive the physically correct
 * in-focus band. Values are written by the lens/body, so the cache lines are
 * dropped before each read (same reason as the DFD map itself). */
#define VA_LENS_FOCUS_DIST          0x08B46B54u /* u32 mm */
#define VA_LENS_APEX                0x08B44746u /* i16 APEX Q8 (Av = 2*log2(N)) */
#define VA_LENS_FOCAL_01MM          0x08B46BD4u /* u16 focal length, 0.1 mm */
#define DOF_COC_MM                  0.029f      /* full-frame circle of confusion */

static const S5SysSvc *s_sys = 0;
static const S5UiSvc  *s_ui  = 0;
static S5UiHandle      s_hud_handle = S5_UI_INVALID_HANDLE;
static int32_t         s_enabled    = 1;
static int32_t         s_fmap_mode  = 0; /* 0=five-band, 1=in-focus only */
static int32_t         s_fmap_alpha = 60;
static int32_t         s_fmap_anchor = DOF_FMAP_ANCHOR;
static int32_t         s_fmap_tol    = 1;
static int32_t         s_fmap_fine   = 1; /* 2x bilinear grid */
static int32_t         s_fmap_dof    = 1; /* 1=physical in-focus band, 0=manual tol */
static int32_t         s_stable_mode = 0; /* 1=reject unexplained global jumps */
static volatile uint8_t s_deinited  = 0u; /* read by HUD render, set by unload */
static uint8_t         s_cfg_ready;       /* on_config_ready has applied KV */
/* Focus-map filters: raw snapshot, smoothed 23x15, two temporal history
 * frames, 46x30 Q3 render grid, band ids and the merge scratch mask.
 * 360*4 + 1440*3 = 5,760 B, well inside the 64 KiB .bss budget. */
static uint8_t         s_fmap_raw[DOF_FMAP_W * DOF_FMAP_H];
static uint8_t         s_fmap_smooth[DOF_FMAP_W * DOF_FMAP_H];
static uint8_t         s_fmap_prev[DOF_FMAP_W * DOF_FMAP_H];
static uint8_t         s_fmap_h1[DOF_FMAP_W * DOF_FMAP_H];
static uint8_t         s_fmap_h2[DOF_FMAP_W * DOF_FMAP_H]; /* stable mode 5-frame median */
static uint8_t         s_fmap_h3[DOF_FMAP_W * DOF_FMAP_H];
static uint8_t         s_fmap_out[DOF_FMAP_OW * DOF_FMAP_OH];
static uint8_t         s_fmap_band[DOF_FMAP_OW * DOF_FMAP_OH];
static uint8_t         s_fmap_done[DOF_FMAP_OW * DOF_FMAP_OH];
static uint8_t         s_fmap_tmp[DOF_FMAP_W * DOF_FMAP_H];  /* torn-read check */
static uint8_t         s_fmap_hold[DOF_FMAP_W * DOF_FMAP_H]; /* last valid code */
static uint8_t         s_fmap_age[DOF_FMAP_W * DOF_FMAP_H];  /* frames held */
static uint8_t         s_band_prev[DOF_FMAP_OW * DOF_FMAP_OH]; /* hysteresis */
static uint8_t         s_fmap_init;
static uint8_t         s_fmap_params_dirty; /* menu/band params changed: bypass dedup once */
static uint8_t         s_band_valid;      /* s_fmap_band holds a drawable frame */
/* Last [lo_q3, hi_q3] actually applied to the band map: physical-band changes
 * (aperture/zoom/focus distance) must also bypass snapshot dedup. */
static int32_t         s_band_geom_lo_q3;
static int32_t         s_band_geom_hi_q3;
static uint8_t         s_band_geom_valid;
static uint8_t         s_lv_active;       /* clean live view last frame */
static uint32_t        s_last_pipe_ms;    /* last full pipeline run */
static uint8_t         s_pipe_bands __attribute__((used)); /* 5 or 3, QEMU telemetry */
/* Stable-mode gate state: last accepted sample and one pending candidate. */
static uint8_t         s_gate_valid;
static uint8_t         s_gate_pend;
static int16_t         s_gate_prev_med;
static int16_t         s_gate_pend_med;
static uint32_t        s_gate_prev_focus;
static uint32_t        s_gate_pend_focus;
static uint16_t        s_gate_prev_focal;
static uint16_t        s_gate_pend_focal;
static uint32_t        s_gate_rejected __attribute__((used)); /* QEMU telemetry */
/* Per-cell gate state (Q3 references shifted by the focus prediction). */
static uint16_t        s_cell_ref[DOF_FMAP_W * DOF_FMAP_H];
static uint16_t        s_cell_pend[DOF_FMAP_W * DOF_FMAP_H];
static uint32_t        s_cell_prev_focus;
static uint16_t        s_cell_prev_focal;
static uint8_t         s_cell_prev_valid;
static uint32_t        s_cell_rejected __attribute__((used)); /* QEMU telemetry */
/* Stable-mode v4 snapshot dedup state. */
static uint8_t         s_fmap_last_raw[DOF_FMAP_W * DOF_FMAP_H];
static uint8_t         s_last_raw_valid;
static uint8_t         s_same_run;
static uint8_t         s_forced_done;
static uint32_t        s_dedup_skips __attribute__((used)); /* QEMU telemetry */

static void dof_cell_pend_clear(void);

static int32_t dof_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int32_t dof_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static uint8_t dof_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

/* The DFD map lives in Bank-0 cached DRAM (0x07000000..0x40000000) and is
 * written by the ISP/AF core, not by us. The 1,440 B block is re-read every
 * 100 ms, so once its lines are resident they are never evicted and the plugin
 * keeps seeing the snapshot from the first read. That is invisible in photo
 * live view (the LV pipeline floods the cache) but freezes the map in video
 * mode, where uiTSK is almost idle. Drop the lines before every snapshot. */
static void dof_map_sync(void) {
    if (s_sys && s_sys->dcache_clean_inv)
        s_sys->dcache_clean_inv(VA_DFD_MAP_BASE,
                                (uint32_t)DOF_FMAP_H * 2u * DOF_FMAP_STRIDE);
}

static void dof_read_map_cells(uint8_t *dst) {
    for (int32_t r = 0; r < DOF_FMAP_H; ++r) {
        for (int32_t c = 0; c < DOF_FMAP_W; ++c) {
            dst[(uint32_t)r * DOF_FMAP_W + (uint32_t)c] =
                dof_rd8(VA_DFD_MAP_BASE +
                        (uint32_t)(r * 2) * DOF_FMAP_STRIDE +
                        DOF_FMAP_CELL_OFFSET +
                        (uint32_t)c * 2u);
        }
    }
}

static int dof_map_differs(const uint8_t *a, const uint8_t *b) {
    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i)
        if (a[i] != b[i]) return 1;
    return 0;
}

static uint16_t dof_rd16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static uint32_t dof_rd32(uint32_t va) {
    return *(const volatile uint32_t *)(uintptr_t)va;
}

/* Median code of a raw 23x15 snapshot (valid codes 0..30). Returns -1 when
 * there are no valid cells; *valid_out gets the valid-cell count. */
static int32_t dof_raw_median_code(const uint8_t *raw, int32_t *valid_out) {
    uint16_t hist[31];
    for (int32_t i = 0; i < 31; ++i) hist[i] = 0u;

    int32_t n = 0;
    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i) {
        uint8_t v = raw[i];
        if (v > 0x1Eu) continue;
        ++hist[v];
        ++n;
    }
    if (valid_out) *valid_out = n;
    if (n == 0) return -1;

    int32_t half = (n + 1) / 2;
    int32_t acc = 0;
    for (int32_t i = 0; i <= 30; ++i) {
        acc += hist[i];
        if (acc >= half) return i;
    }
    return 30;
}

/* log2(a/b) for a, b > 0, built on dof_log2_1p (no libm). */
static float dof_log2_ratio(float a, float b) {
    if (a >= b) return dof_log2_1p((a - b) / b);
    return -dof_log2_1p((b - a) / a);
}

/* Read the focus distance and focal length used by the stable-mode gate.
 * Returns 0 when the lens reports nothing usable (MF lens / adapter). */
static int dof_lens_focus_focal(uint32_t *focus_mm, uint16_t *focal_01) {
    if (s_sys && s_sys->dcache_clean_inv) {
        s_sys->dcache_clean_inv(VA_LENS_FOCUS_DIST, 4u);
        s_sys->dcache_clean_inv(VA_LENS_FOCAL_01MM, 2u);
    }
    uint32_t d = dof_rd32(VA_LENS_FOCUS_DIST);
    uint16_t f = dof_rd16(VA_LENS_FOCAL_01MM);
    *focus_mm = d;
    *focal_01 = f;
    return (d >= 40u && d <= 200000u && f >= 40u && f <= 6000u) ? 1 : 0;
}

static void dof_cell_gate_reset(void) {
    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i) {
        s_cell_ref[i]  = DOF_CELL_INVALID;
        s_cell_pend[i] = DOF_CELL_INVALID;
    }
    s_cell_prev_focus = 0u;
    s_cell_prev_focal = 0u;
    s_cell_prev_valid = 0u;
}

/* Drop only the one-frame per-cell candidates; keep the accepted references.
 * A dedup-skipped snapshot is not a new measurement and must not confirm a
 * pending cell candidate. */
static void dof_cell_pend_clear(void) {
    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i)
        s_cell_pend[i] = DOF_CELL_INVALID;
}

static void dof_gate_reset(void) {
    s_gate_valid = 0u;
    s_gate_pend = 0u;
    s_gate_prev_med = 0;
    s_gate_pend_med = 0;
    s_gate_prev_focus = 0u;
    s_gate_pend_focus = 0u;
    s_gate_prev_focal = 0u;
    s_gate_pend_focal = 0u;
    dof_cell_gate_reset();
}

static void dof_dedup_reset(void) {
    s_last_raw_valid = 0u;
    s_same_run = 0u;
    s_forced_done = 0u;
    s_dedup_skips = 0u;
}

static void dof_store_last_raw(const uint8_t *src) {
    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i)
        s_fmap_last_raw[i] = src[i];
    s_last_raw_valid = 1u;
}

static void dof_gate_store(int32_t med, uint32_t focus_mm, uint16_t focal_01) {
    s_gate_prev_med = (int16_t)med;
    s_gate_prev_focus = focus_mm;
    s_gate_prev_focal = focal_01;
    s_gate_valid = 1u;
    s_gate_pend = 0u;
}

/* Returns 1 to accept the frame, 0 to reject it (hold the previous bands).
 *
 * A static scene obeys code = 8 + 4.5*log2(D / focus), so when only the lens
 * focus distance changes the whole map shifts by 4.5*log2(f_prev/f_now) codes.
 * If the observed median shift disagrees with that prediction, the DFD frame
 * is treated as a measurement glitch and dropped; two consecutive frames that
 * agree with each other are accepted instead (so a real scene change is only
 * delayed by one frame). */
static int dof_gate_accept(int32_t med, uint32_t focus_mm, uint16_t focal_01) {
    if (!s_gate_valid) {
        dof_gate_store(med, focus_mm, focal_01);
        return 1;
    }
    if (focal_01 + DOF_GATE_FOCAL_TOL_01MM < s_gate_prev_focal ||
        focal_01 > s_gate_prev_focal + DOF_GATE_FOCAL_TOL_01MM) {
        dof_gate_store(med, focus_mm, focal_01);
        return 1;
    }

    float exp_q3 = 36.0f * dof_log2_ratio((float)s_gate_prev_focus, (float)focus_mm);
    float obs_q3 = (float)(med - s_gate_prev_med) * 8.0f;
    float res = obs_q3 - exp_q3;
    if (res < 0.0f) res = -res;
    if (res <= (float)DOF_GATE_THRESHOLD_Q3) {
        dof_gate_store(med, focus_mm, focal_01);
        return 1;
    }

    if (s_gate_pend) {
        float dmed = (float)(med - s_gate_pend_med) * 8.0f;
        if (dmed < 0.0f) dmed = -dmed;
        float dfoc = 36.0f * dof_log2_ratio((float)s_gate_pend_focus, (float)focus_mm);
        if (dfoc < 0.0f) dfoc = -dfoc;
        if (dmed <= (float)DOF_GATE_CONFIRM_Q3 && dfoc <= (float)DOF_GATE_CONFIRM_Q3) {
            dof_gate_store(med, focus_mm, focal_01);
            /* The new global state is already confirmed; rebuild the
             * per-cell references from this frame instead of asking the
             * cells to confirm the same change again. */
            dof_cell_gate_reset();
            return 1;
        }
    }

    s_gate_pend = 1u;
    s_gate_pend_med = (int16_t)med;
    s_gate_pend_focus = focus_mm;
    s_gate_pend_focal = focal_01;
    ++s_gate_rejected;
    return 0;
}

/* Per-cell focus-predicted gate (introduced in stable mode v2, active in v4).
 *
 * Each cell keeps its last accepted code in Q3. Every accepted frame shifts
 * all references by the focus-predicted global shift 4.5*log2(f_prev/f_now)
 * (36 Q3 per doubling). A cell whose code deviates from its shifted reference
 * by more than DOF_CELL_THR_Q3 (2 codes) is treated as a suspect measurement:
 * it is held at the predicted code for this frame and only accepted when the
 * next frame shows the same new value (within DOF_CELL_CONFIRM_Q3).
 * This catches local block flips, single-cell spikes and partial row updates
 * that the global median gate cannot see. The raw cells are overwritten in
 * place, so the existing spatial/temporal filters see the gated values. */
static void dof_cell_gate_apply(uint8_t *raw, uint32_t focus_mm, uint16_t focal_01) {
    const uint32_t n = (uint32_t)DOF_FMAP_W * DOF_FMAP_H;

    if (!s_cell_prev_valid ||
        focal_01 + DOF_GATE_FOCAL_TOL_01MM < s_cell_prev_focal ||
        focal_01 > s_cell_prev_focal + DOF_GATE_FOCAL_TOL_01MM) {
        for (uint32_t i = 0u; i < n; ++i) {
            uint8_t v = raw[i];
            s_cell_ref[i]  = (v <= 0x1Eu) ? (uint16_t)((uint16_t)v * 8u) : DOF_CELL_INVALID;
            s_cell_pend[i] = DOF_CELL_INVALID;
        }
        s_cell_prev_focus = focus_mm;
        s_cell_prev_focal = focal_01;
        s_cell_prev_valid = 1u;
        return;
    }

    float dq = 36.0f * dof_log2_ratio((float)s_cell_prev_focus, (float)focus_mm);
    int32_t dq3 = (int32_t)(dq + (dq >= 0.0f ? 0.5f : -0.5f));

    /* Held codes from the invalid-cell hold belong to the previous focus
     * plane; shift them with the focus telemetry so a held patch does not
     * keep its old-focus colour after a focus change. */
    int32_t shift = (dq3 >= 0) ? ((dq3 + 4) / 8) : -((-dq3 + 4) / 8);
    if (shift != 0) {
        for (uint32_t i = 0u; i < n; ++i) {
            uint8_t h = s_fmap_hold[i];
            if (h <= 0x1Eu) {
                int32_t nh = (int32_t)h + shift;
                if (nh < 0) nh = 0;
                if (nh > 30) nh = 30;
                s_fmap_hold[i] = (uint8_t)nh;
            }
        }
    }

    for (uint32_t i = 0u; i < n; ++i) {
        uint8_t v = raw[i];
        if (v > 0x1Eu) {
            if (s_cell_ref[i] != DOF_CELL_INVALID) {
                int32_t pred = (int32_t)s_cell_ref[i] + dq3;
                if (pred < 0) pred = 0;
                if (pred > 240) pred = 240;
                s_cell_ref[i] = (uint16_t)pred;
            }
            s_cell_pend[i] = DOF_CELL_INVALID;
            continue;
        }
        int32_t cur = (int32_t)v * 8;
        if (s_cell_ref[i] == DOF_CELL_INVALID) {
            s_cell_ref[i] = (uint16_t)cur;
            s_cell_pend[i] = DOF_CELL_INVALID;
            continue;
        }
        int32_t pred = (int32_t)s_cell_ref[i] + dq3;
        if (pred < 0) pred = 0;
        if (pred > 240) pred = 240;
        s_cell_ref[i] = (uint16_t)pred;

        int32_t diff = cur - pred;
        if (diff < 0) diff = -diff;
        if (diff <= DOF_CELL_THR_Q3) {
            s_cell_ref[i] = (uint16_t)cur;
            s_cell_pend[i] = DOF_CELL_INVALID;
            continue;
        }
        if (s_cell_pend[i] != DOF_CELL_INVALID) {
            int32_t pd = cur - (int32_t)s_cell_pend[i];
            if (pd < 0) pd = -pd;
            if (pd <= DOF_CELL_CONFIRM_Q3) {
                s_cell_ref[i] = (uint16_t)cur;
                s_cell_pend[i] = DOF_CELL_INVALID;
                continue;
            }
        }
        /* Suspect: hold the predicted code and remember the candidate. */
        s_cell_pend[i] = (uint16_t)cur;
        raw[i] = (uint8_t)((pred + 4) / 8);
        ++s_cell_rejected;
    }
    s_cell_prev_focus = focus_mm;
    s_cell_prev_focal = focal_01;
}


/* Physical in-focus band from lens telemetry.
 *
 *   H   = f^2 / (N * c)                hyperfocal distance (mm)
 *   u   = d / H                        (d = focus distance, N = f-number)
 *   near/d = 1 / (1 + u)   far/d = 1 / (1 - u)
 *
 * and the DFD model code = anchor + 4.5*log2(distance / d), so
 *   lo = anchor - 4.5*log2(1+u)        hi = anchor + 4.5*log2(1/(1-u))
 *
 * The band is clamped to at least +-1 code: the DFD map itself is quantised at
 * one code (~0.22 stop), so a narrower band would only flicker. Returns 0 when
 * the lens reports nothing usable (MF lens / adapter), so the caller can fall
 * back to the manual tolerance. */
static int32_t dof_phys_band(int32_t anchor, int32_t *lo_q3, int32_t *hi_q3) {
    if (s_sys && s_sys->dcache_clean_inv) {
        s_sys->dcache_clean_inv(VA_LENS_FOCUS_DIST, 4u);
        s_sys->dcache_clean_inv(VA_LENS_APEX, 2u);
        s_sys->dcache_clean_inv(VA_LENS_FOCAL_01MM, 2u);
    }

    uint32_t d_mm = dof_rd32(VA_LENS_FOCUS_DIST);
    int32_t  av   = (int32_t)(int16_t)dof_rd16(VA_LENS_APEX);
    uint32_t f10  = (uint32_t)dof_rd16(VA_LENS_FOCAL_01MM);

    if (d_mm < 40u || d_mm > 200000u) return 0;
    if (av < 0 || av > 4096) return 0;           /* f/1.0 .. f/256 */
    if (f10 < 40u || f10 > 6000u) return 0;      /* 4 mm .. 600 mm */

    float f = (float)f10 * 0.1f;
    float n = dof_pow2((float)av / 512.0f);      /* Av Q8 -> f-number */
    float u = (float)d_mm * n * DOF_COC_MM / (f * f);
    if (u < 0.0005f) u = 0.0005f;

    float dn = 4.5f * dof_log2_1p(u);
    float df = dof_df_from_u(u);                 /* real far limit, capped at code 30 */

    int32_t lo = anchor * 8 - (int32_t)(dn * 8.0f + 0.5f);
    int32_t hi = anchor * 8 + (int32_t)(df * 8.0f + 0.5f);

    if (lo > anchor * 8 - 8) lo = anchor * 8 - 8;
    if (hi < anchor * 8 + 8) hi = anchor * 8 + 8;
    if (lo < 0)   lo = 0;
    if (hi > 240) hi = 240;

    *lo_q3 = lo;
    *hi_q3 = hi;
    return 1;
}

static int dof_is_clean_live_view(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open()) return 0;
    if (dof_rd8(VA_VA_MODE_U8) == 2u) return 0;
    if (s5_mmio_rd16(VA_OSD_SCREEN_ID) != 0x1001u) return 0;
    if (dof_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        dof_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        dof_rd8(VA_OSD_STATE_BASE + 2u) != 0u) return 0;
    if (s5_mmio_rd16(VA_OSD_STATE_BASE + 4u) != 0u) return 0;
    if (dof_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        dof_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u) return 0;
    return 1;
}

/* Sony-style DFD focus map.
 *
 * Native data is 23 x 15 codes where 8 is the current focus plane and 0x1F
 * means "no DFD output". The HUD renders that on a 2x bilinear grid (46 x 30)
 * and classifies each grid cell into five bands:
 *
 *   band 1  deep near  (red)
 *   band 2  near edge   (orange)
 *   band 3  in focus    (green)
 *   band 4  far edge    (light blue)
 *   band 5  deep far    (blue)
 *   band 0  no DFD      (not drawn)
 *
 * Denoise: 3x3 spatial median + 3-frame temporal median over the last three
 * INPUT samples (removes single-frame flicker, converges in two frames).
 * Draw cost, in order: greedy 2-D merge -> 3-band collapse -> per-row runs ->
 * skip the map for this frame. */
static uint8_t dof_fmap_median3(int32_t r, int32_t c) {
    uint8_t v[9];
    uint32_t n = 0u;

    for (int32_t dr = -1; dr <= 1; ++dr) {
        for (int32_t dc = -1; dc <= 1; ++dc) {
            int32_t rr = r + dr;
            int32_t cc = c + dc;
            if (rr < 0 || rr >= DOF_FMAP_H || cc < 0 || cc >= DOF_FMAP_W)
                continue;
            uint8_t x = s_fmap_raw[(uint32_t)rr * DOF_FMAP_W + (uint32_t)cc];
            if (x == DOF_FMAP_INVALID || x > 0x1Eu)
                continue;
            v[n++] = x;
        }
    }

    if (n == 0u)
        return DOF_FMAP_INVALID;
    if (n < 5u) {
        uint8_t ctr = s_fmap_raw[(uint32_t)r * DOF_FMAP_W + (uint32_t)c];
        return (ctr == DOF_FMAP_INVALID || ctr > 0x1Eu) ? DOF_FMAP_INVALID : ctr;
    }

    for (uint32_t i = 1u; i < n; ++i) {
        uint8_t key = v[i];
        uint32_t j = i;
        while (j > 0u && v[j - 1u] > key) {
            v[j] = v[j - 1u];
            --j;
        }
        v[j] = key;
    }
    return v[n / 2u];
}

/* Q3 code (code * 8, max 240) or 0xFF for "no DFD here". */
static uint16_t dof_fmap_q3(int32_t r, int32_t c) {
    uint8_t v = s_fmap_smooth[(uint32_t)r * DOF_FMAP_W + (uint32_t)c];
    return (v == DOF_FMAP_INVALID) ? 0xFFu : (uint16_t)((uint16_t)v * 8u);
}

/* Validity-weighted bilinear mix with a nearest-neighbour override on strong
 * depth steps. Holes (0xFF) do not pull a valid neighbour across the whole
 * cell: the weights of the missing corners are dropped and the remaining ones
 * renormalised. A cell with no valid corner stays 0xFF. */
static uint16_t dof_fmap_bilinear(uint16_t a, uint16_t b,
                                  uint16_t c, uint16_t d,
                                  int32_t wx, int32_t wy) {
    uint32_t wa = (uint32_t)(8 - wx) * (uint32_t)(8 - wy);
    uint32_t wb = (uint32_t)wx       * (uint32_t)(8 - wy);
    uint32_t wc = (uint32_t)(8 - wx) * (uint32_t)wy;
    uint32_t wd = (uint32_t)wx       * (uint32_t)wy;
    uint32_t sum = 0u;
    uint32_t acc = 0u;

    uint16_t vmin = 0xFFu;
    uint16_t vmax = 0u;
    const uint16_t cv[4] = { a, b, c, d };

    for (uint32_t i = 0u; i < 4u; ++i) {
        if (cv[i] == 0xFFu) continue;
        if (cv[i] < vmin) vmin = cv[i];
        if (cv[i] > vmax) vmax = cv[i];
    }
    if (vmin > vmax) return 0xFFu;

    /* Strong depth step between the corners (>= 3 codes): bilinear would
     * invent an intermediate depth that does not exist in the scene, painting
     * a false orange/light-blue fringe along every object edge. Use the
     * nearest valid corner instead so the step stays where the data says. */
    if ((uint32_t)(vmax - vmin) >= 24u) {
        uint32_t best_w = 0u;
        uint16_t best_v = 0xFFu;
        const uint32_t cw[4] = { wa, wb, wc, wd };
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (cv[i] != 0xFFu && cw[i] > best_w) {
                best_w = cw[i];
                best_v = cv[i];
            }
        }
        if (best_v != 0xFFu) return best_v;
    }

    if (a != 0xFFu) { sum += wa; acc += wa * a; }
    if (b != 0xFFu) { sum += wb; acc += wb * b; }
    if (c != 0xFFu) { sum += wc; acc += wc * c; }
    if (d != 0xFFu) { sum += wd; acc += wd * d; }

    if (sum == 0u) return 0xFFu;
    return (uint16_t)((acc + sum / 2u) / sum);
}

/* Build the 46 x 30 render grid from the 23 x 15 smoothed map. */
static void dof_fmap_build(void) {
    int32_t fine = s_fmap_fine ? 1 : 0;

    for (int32_t R = 0; R < DOF_FMAP_OH; ++R) {
        int32_t sy = R * 4 - 2; /* Q3 source-row position: R/2 - 0.25 cells */
        int32_t ry;
        int32_t wy;
        if (sy <= 0) {
            ry = 0;
            wy = 0;
        } else {
            ry = sy >> 3;
            wy = sy & 7;
            if (ry > DOF_FMAP_H - 1) ry = DOF_FMAP_H - 1;
            if (ry == DOF_FMAP_H - 1) wy = 0;
        }
        int32_t ry2 = (ry + 1 < DOF_FMAP_H) ? (ry + 1) : ry;
        uint32_t dst = (uint32_t)R * DOF_FMAP_OW;

        if (!fine) {
            /* Nearest neighbour: output R maps to source row R/2 (the cell
             * centre sits at output R = 2r + 0.5, so floor(R/2)). */
            int32_t rn = R >> 1;
            for (int32_t C = 0; C < DOF_FMAP_OW; ++C) {
                uint8_t v = s_fmap_smooth[(uint32_t)rn * DOF_FMAP_W + (uint32_t)(C >> 1)];
                s_fmap_out[dst + (uint32_t)C] =
                    (v == DOF_FMAP_INVALID) ? 0xFFu : (uint8_t)((uint32_t)v * 8u);
            }
            continue;
        }

        for (int32_t C = 0; C < DOF_FMAP_OW; ++C) {
            int32_t sx = C * 4 - 2;
            int32_t cx;
            int32_t wx;
            if (sx <= 0) {
                cx = 0;
                wx = 0;
            } else {
                cx = sx >> 3;
                wx = sx & 7;
                if (cx > DOF_FMAP_W - 1) cx = DOF_FMAP_W - 1;
                if (cx == DOF_FMAP_W - 1) wx = 0;
            }
            int32_t cx2 = (cx + 1 < DOF_FMAP_W) ? (cx + 1) : cx;

            uint16_t a = dof_fmap_q3(ry,  cx);
            uint16_t b = dof_fmap_q3(ry,  cx2);
            uint16_t c = dof_fmap_q3(ry2, cx);
            uint16_t d = dof_fmap_q3(ry2, cx2);

            uint16_t v = dof_fmap_bilinear(a, b, c, d, wx, wy);

            s_fmap_out[dst + (uint32_t)C] = (v == 0xFFu) ? 0xFFu : (uint8_t)v;
        }
    }
}

/* bands = 5: red / orange / green / light blue / blue.
 * bands = 3: red / green / blue (cost fallback). */
static void dof_fmap_classify(int32_t bands, int32_t lo_q3, int32_t hi_q3) {
    uint32_t n = (uint32_t)DOF_FMAP_OW * (uint32_t)DOF_FMAP_OH;

    for (uint32_t i = 0u; i < n; ++i) {
        uint8_t v = s_fmap_out[i];
        if (v == 0xFFu) {
            s_fmap_band[i] = 0u;
            continue;
        }
        int32_t q = (int32_t)v;
        if (bands == 5) {
            if (q < lo_q3 - 8)       s_fmap_band[i] = 1u;
            else if (q < lo_q3)      s_fmap_band[i] = 2u;
            else if (q <= hi_q3)     s_fmap_band[i] = 3u;
            else if (q <= hi_q3 + 8) s_fmap_band[i] = 4u;
            else                     s_fmap_band[i] = 5u;
        } else {
            if (q < lo_q3)           s_fmap_band[i] = 1u;
            else if (q <= hi_q3)     s_fmap_band[i] = 3u;
            else                     s_fmap_band[i] = 5u;
        }
    }
}

/* Q3 range covered by one band (inclusive). */
static void dof_band_range(uint8_t band, int32_t lo_q3, int32_t hi_q3,
                           int32_t *lo, int32_t *hi) {
    switch (band) {
        case 1u: *lo = -4096;      *hi = lo_q3 - 9;  break;
        case 2u: *lo = lo_q3 - 8;  *hi = lo_q3 - 1;  break;
        case 3u: *lo = lo_q3;      *hi = hi_q3;      break;
        case 4u: *lo = hi_q3 + 1;  *hi = hi_q3 + 8;  break;
        case 5u: *lo = hi_q3 + 9;  *hi = 4096;       break;
        default: *lo = 0;          *hi = -1;         break;
    }
}

/* Band hysteresis: a cell only leaves its previous band once its code is more
 * than half a code (4 Q3) past the boundary; stable mode widens the margin to
 * one full code (8 Q3). Without it, a cell sitting on a boundary flips a whole
 * patch between green and blue on consecutive frames. */
static void dof_fmap_hysteresis(int32_t lo_q3, int32_t hi_q3, int32_t bands) {
    uint32_t n = (uint32_t)DOF_FMAP_OW * DOF_FMAP_OH;
    int32_t margin = s_stable_mode ? 8 : 4;

    /* 3-band fallback must not be pulled back into the 5-band edge classes
     * (2/4). Keep the fallback classification and only refresh the history. */
    if (bands != 5) {
        for (uint32_t i = 0u; i < n; ++i)
            s_band_prev[i] = s_fmap_band[i];
        return;
    }

    for (uint32_t i = 0u; i < n; ++i) {
        uint8_t nb = s_fmap_band[i];
        uint8_t pb = s_band_prev[i];
        if (pb >= 1u && pb <= 5u && nb != pb) {
            uint8_t v = s_fmap_out[i];
            if (v != 0xFFu) {
                int32_t lo, hi;
                dof_band_range(pb, lo_q3, hi_q3, &lo, &hi);
                int32_t q = (int32_t)v;
                if (q >= lo - margin && q <= hi + margin)
                    nb = pb;
            }
        }
        s_band_prev[i] = nb;
        s_fmap_band[i] = nb;
    }
}

static uint32_t dof_fmap_rgb(uint8_t band) {
    switch (band) {
        case 1u: return 0xD8342C00u; /* deep near  */
        case 2u: return 0xE07A3000u; /* near edge  */
        case 4u: return 0x3AA0E000u; /* far edge   */
        case 5u: return 0x2A56C800u; /* deep far   */
        default: return 0x38C85C00u; /* in focus   */
    }
}

/* Proportional cell boundaries: keeps the overlay edge-to-edge on any
 * viewport (640/30 truncates to 21 and would leave a strip at the bottom). */
static int32_t dof_fmap_px(int32_t i, int32_t vp, int32_t n) {
    return (i * vp) / n;
}

/* Row-wise run-length fallback, used only if the 2-D mesh exceeds its budget. */
static int32_t dof_fmap_rows(int32_t vp_w, int32_t vp_h, uint32_t alpha, int32_t draw) {
    int32_t rects = 0;

    for (int32_t R = 0; R < DOF_FMAP_OH; ++R) {
        uint32_t row = (uint32_t)R * DOF_FMAP_OW;
        int32_t y0 = dof_fmap_px(R, vp_h, DOF_FMAP_OH);
        int32_t y1 = dof_fmap_px(R + 1, vp_h, DOF_FMAP_OH);
        int32_t start = -1;
        uint8_t cur = 0u;

        for (int32_t C = 0; C <= DOF_FMAP_OW; ++C) {
            uint8_t b = (C < DOF_FMAP_OW) ? s_fmap_band[row + (uint32_t)C] : 0u;

            if (start >= 0 && b != cur) {
                if (cur == 3u || s_fmap_mode == 0) {
                    ++rects;
                    if (draw && s_ui && s_ui->gfx_fill_rrect) {
                        int32_t x0 = dof_fmap_px(start, vp_w, DOF_FMAP_OW);
                        int32_t x1 = dof_fmap_px(C, vp_w, DOF_FMAP_OW);
                        s_ui->gfx_fill_rrect(x0, y0, x1 - x0, y1 - y0, 0,
                                             dof_fmap_rgb(cur) | alpha);
                    }
                }
                start = -1;
            }
            if (b != 0u && start < 0) {
                start = C;
                cur = b;
            }
        }
    }
    return rects;
}

/* Greedy 2-D rectangle merge: one rectangle covers the largest same-band area
 * it can, so large uniform regions become a single tall rect with no internal
 * seams. Returns the rectangle count; draws only when draw != 0. */
static int32_t dof_fmap_mesh(int32_t vp_w, int32_t vp_h, uint32_t alpha, int32_t draw) {
    uint32_t n = (uint32_t)DOF_FMAP_OW * (uint32_t)DOF_FMAP_OH;

    for (uint32_t i = 0u; i < n; ++i)
        s_fmap_done[i] = 0u;

    int32_t rects = 0;
    for (uint8_t band = 1u; band <= 5u; ++band) {
        if (s_fmap_mode == 1 && band != 3u)
            continue;

        for (int32_t R = 0; R < DOF_FMAP_OH; ++R) {
            for (int32_t C = 0; C < DOF_FMAP_OW; ++C) {
                uint32_t idx = (uint32_t)R * DOF_FMAP_OW + (uint32_t)C;
                if (s_fmap_done[idx] || s_fmap_band[idx] != band)
                    continue;

                int32_t e = C;
                while (e < DOF_FMAP_OW) {
                    uint32_t p = (uint32_t)R * DOF_FMAP_OW + (uint32_t)e;
                    if (s_fmap_done[p] || s_fmap_band[p] != band)
                        break;
                    ++e;
                }

                int32_t r2 = R + 1;
                while (r2 < DOF_FMAP_OH) {
                    int32_t k = C;
                    uint32_t row = (uint32_t)r2 * DOF_FMAP_OW;
                    while (k < e) {
                        uint32_t p = row + (uint32_t)k;
                        if (s_fmap_done[p] || s_fmap_band[p] != band)
                            break;
                        ++k;
                    }
                    if (k < e)
                        break;
                    ++r2;
                }

                for (int32_t rr = R; rr < r2; ++rr) {
                    uint32_t row = (uint32_t)rr * DOF_FMAP_OW;
                    for (int32_t cc = C; cc < e; ++cc)
                        s_fmap_done[row + (uint32_t)cc] = 1u;
                }

                ++rects;
                if (draw && s_ui && s_ui->gfx_fill_rrect) {
                    int32_t x0 = dof_fmap_px(C,  vp_w, DOF_FMAP_OW);
                    int32_t x1 = dof_fmap_px(e,  vp_w, DOF_FMAP_OW);
                    int32_t y0 = dof_fmap_px(R,  vp_h, DOF_FMAP_OH);
                    int32_t y1 = dof_fmap_px(r2, vp_h, DOF_FMAP_OH);
                    s_ui->gfx_fill_rrect(x0, y0, x1 - x0, y1 - y0, 0,
                                         dof_fmap_rgb(band) | alpha);
                }
            }
        }
    }
    return rects;
}

static void dof_reset_temporal(void) {
    s_fmap_init   = 0u;
    s_fmap_params_dirty = 0u;
    s_band_valid  = 0u;
    s_band_geom_valid = 0u;
    s_band_geom_lo_q3 = 0;
    s_band_geom_hi_q3 = 0;
    s_last_pipe_ms = 0u;
    dof_gate_reset();
    dof_dedup_reset();
    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i) {
        s_fmap_smooth[i] = DOF_FMAP_INVALID;
        s_fmap_prev[i]   = DOF_FMAP_INVALID;
        s_fmap_h1[i]     = DOF_FMAP_INVALID;
        s_fmap_h2[i]     = DOF_FMAP_INVALID;
        s_fmap_h3[i]     = DOF_FMAP_INVALID;
        s_fmap_hold[i]   = DOF_FMAP_INVALID;
        s_fmap_age[i]    = 3u;
    }
    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_OW * DOF_FMAP_OH; ++i) {
        s_fmap_band[i] = 0u;
        s_band_prev[i] = 0u;
    }
}

/* Draw the existing band map without re-running the pipeline. Used on every
 * frame inside the 100 ms window and when a torn snapshot is rejected. */
static void dof_draw_band_rects(int32_t vp_w, int32_t vp_h, uint32_t alpha) {
    int32_t rects = dof_fmap_mesh(vp_w, vp_h, alpha, 0);
    if (rects <= DOF_FMAP_MAX_RECTS) {
        (void)dof_fmap_mesh(vp_w, vp_h, alpha, 1);
        return;
    }
    rects = dof_fmap_rows(vp_w, vp_h, alpha, 0);
    if (rects <= DOF_FMAP_HARD_RECTS)
        (void)dof_fmap_rows(vp_w, vp_h, alpha, 1);
}

static void dof_draw_focus_map(int32_t vp_w, int32_t vp_h) {
    if (!s_ui || !s_ui->gfx_fill_rrect)
        return;
    if (vp_w / DOF_FMAP_OW < 2 || vp_h / DOF_FMAP_OH < 2)
        return;

    /* Entering clean Live View starts a fresh temporal history; leaving it
     * stops the pipeline so a later return does not blend stale frames. */
    if (!dof_is_clean_live_view()) {
        s_lv_active = 0u;
        return;
    }
    if (!s_lv_active) {
        s_lv_active = 1u;
        dof_reset_temporal();
    }

    int32_t anchor = dof_clamp_i32(s_fmap_anchor, 3, 15);
    int32_t tol    = dof_clamp_i32(s_fmap_tol, 0, 4);
    /* Menu value is an opacity percentage (20..90), not a raw 0..255 alpha. */
    uint32_t alpha = dof_alpha_from_pct(s_fmap_alpha);
    int32_t lo_q3  = (anchor - tol) * 8;
    int32_t hi_q3  = (anchor + tol) * 8;

    /* HUD draws every eglSwapBuffers; the pipeline is limited to 10 Hz. */
    uint32_t now_ms = (s_sys && s_sys->tick_ms) ? s_sys->tick_ms() : 0u;
    if (s_last_pipe_ms != 0u &&
        (uint32_t)(now_ms - s_last_pipe_ms) < DOF_PIPE_INTERVAL_MS) {
        if (s_band_valid)
            dof_draw_band_rects(vp_w, vp_h, alpha);
        return;
    }
    s_last_pipe_ms = now_ms;

    /* Prefer the physically derived band; it adapts to focal length, aperture
     * and focus distance, and falls back to the manual tolerance when the lens
     * reports nothing usable. */
    if (s_fmap_dof) {
        int32_t plo = lo_q3;
        int32_t phi = hi_q3;
        if (dof_phys_band(anchor, &plo, &phi)) {
            lo_q3 = plo;
            hi_q3 = phi;
        }
    }
    uint8_t band_geom_changed =
        (!s_band_geom_valid ||
         lo_q3 != s_band_geom_lo_q3 || hi_q3 != s_band_geom_hi_q3) ? 1u : 0u;

    /* 1. Snapshot the raw 23x15 codes. The AF engine may rewrite the block
     * while we read it; drop the cached lines before EACH read, otherwise the
     * second read would reuse the first snapshot and the tear check is a
     * no-op. */
    dof_map_sync();
    dof_read_map_cells(s_fmap_raw);
    dof_map_sync();
    dof_read_map_cells(s_fmap_tmp);
    if (dof_map_differs(s_fmap_raw, s_fmap_tmp)) {
        dof_map_sync();
        dof_read_map_cells(s_fmap_raw);
        if (dof_map_differs(s_fmap_raw, s_fmap_tmp)) {
            /* Still moving: keep drawing the previous band, never blank. */
            if (s_band_valid)
                dof_draw_band_rects(vp_w, vp_h, alpha);
            return;
        }
    }

    /* 2. 3x3 spatial median + 3-frame temporal median over the last three
     * INPUT samples. Invalid cells stay invalid. */
    /* A fully empty raw map means the DFD engine produced nothing (stopped
     * down aperture / featureless scene), not a transient hole: drop the hold
     * immediately so the overlay disappears instead of lingering. */
    int32_t raw_valid = 0;
    int32_t raw_med = dof_raw_median_code(s_fmap_raw, &raw_valid);
    if (raw_valid == 0) {
        for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i) {
            s_fmap_smooth[i] = DOF_FMAP_INVALID;
            s_fmap_prev[i]   = DOF_FMAP_INVALID;
            s_fmap_h1[i]     = DOF_FMAP_INVALID;
            s_fmap_h2[i]     = DOF_FMAP_INVALID;
            s_fmap_h3[i]     = DOF_FMAP_INVALID;
            s_fmap_hold[i]   = DOF_FMAP_INVALID;
            s_fmap_age[i]    = 3u;
        }
        /* Also drop the hysteresis/band history: a stale 46x30 band map would
         * otherwise hold a returning cell in its pre-blackout band. */
        for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_OW * DOF_FMAP_OH; ++i) {
            s_fmap_band[i] = 0u;
            s_band_prev[i] = 0u;
        }
        s_band_valid = 0u;
        s_band_geom_valid = 0u;
        s_pipe_bands = 0u;
        s_fmap_params_dirty = 0u;
        dof_gate_reset();
        dof_dedup_reset();
        return;
    }

    /* Stable mode v4: skip unchanged DFD snapshots (event-triggered DFD holds
     * the same measurement for many ticks), then apply the tight global gate.
     * A menu/band parameter change (s_fmap_params_dirty) must bypass the skip
     * once so the cached band map is rebuilt with the new parameters even while
     * the DFD snapshot is unchanged. */
    uint8_t force_temporal = 0u;
    if (s_stable_mode) {
        if (s_fmap_params_dirty || band_geom_changed) {
            s_same_run = 1u;
            s_forced_done = 0u;
        } else if (s_last_raw_valid &&
            !dof_map_differs(s_fmap_raw, s_fmap_last_raw)) {
            if (s_same_run < 255u)
                ++s_same_run;
            if (s_same_run < DOF_DEDUP_FRAMES || s_forced_done) {
                ++s_dedup_skips;
                /* A skipped snapshot is not a consecutive candidate frame:
                 * drop any pending global/per-cell candidate so an isolated
                 * glitch cannot bypass the two-frame confirmation. */
                s_gate_pend = 0u;
                dof_cell_pend_clear();
                if (s_band_valid)
                    dof_draw_band_rects(vp_w, vp_h, alpha);
                return;
            }
            s_same_run = (uint8_t)DOF_DEDUP_FRAMES;
            s_forced_done = 1u;
            dof_gate_reset();
            /* Forced acceptance starts a fresh state: drop stale holds too so
             * an invalid cell cannot resurface with an old-focus code. */
            for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i) {
                s_fmap_hold[i] = DOF_FMAP_INVALID;
                s_fmap_age[i]  = 3u;
            }
            force_temporal = 1u;
        } else {
            s_same_run = 1u;
            s_forced_done = 0u;
        }
        uint32_t gate_focus = 0u;
        uint16_t gate_focal = 0u;
        if (dof_lens_focus_focal(&gate_focus, &gate_focal)) {
            if (!dof_gate_accept(raw_med, gate_focus, gate_focal)) {
                if (s_band_valid)
                    dof_draw_band_rects(vp_w, vp_h, alpha);
                return;
            }
            dof_store_last_raw(s_fmap_raw);
            dof_cell_gate_apply(s_fmap_raw, gate_focus, gate_focal);
        } else {
            dof_gate_reset();
            dof_store_last_raw(s_fmap_raw);
        }
    }
    if (s_fmap_params_dirty) {
        /* A menu/band parameter change must reclassify without the old
         * hysteresis history; otherwise a +/-1 code tweak can be swallowed by
         * the 1-code stable-mode margin (and the 0.5-code normal margin). */
        for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_OW * DOF_FMAP_OH; ++i)
            s_band_prev[i] = 0u;
        s_fmap_params_dirty = 0u;
    }

    int32_t valid_cells = 0;
    for (int32_t r = 0; r < DOF_FMAP_H; ++r) {
        for (int32_t c = 0; c < DOF_FMAP_W; ++c) {
            uint32_t i = (uint32_t)r * DOF_FMAP_W + (uint32_t)c;
            uint8_t m = dof_fmap_median3(r, c);

            /* Low-texture cells lose their DFD output for a frame or two and
             * come back. Without a hold the whole patch blinks out and in,
             * which reads as a large jump. Keep the last valid code for up to
             * three frames (300 ms) before letting the cell go transparent. */
            int held = 0;
            if (m == DOF_FMAP_INVALID &&
                s_fmap_hold[i] != DOF_FMAP_INVALID && s_fmap_age[i] < 3u) {
                m = s_fmap_hold[i];
                ++s_fmap_age[i];
                held = 1;
            }

            if (m == DOF_FMAP_INVALID) {
                s_fmap_smooth[i] = DOF_FMAP_INVALID;
                s_fmap_prev[i]   = DOF_FMAP_INVALID;
                s_fmap_h1[i]     = DOF_FMAP_INVALID;
                s_fmap_h2[i]     = DOF_FMAP_INVALID;
                s_fmap_h3[i]     = DOF_FMAP_INVALID;
                s_fmap_age[i]    = 3u;
                continue;
            }

            if (!held) {
                s_fmap_hold[i] = m;
                s_fmap_age[i]  = 0u;
            }

            if (s_stable_mode) {
                /* Stable mode: 5-frame trailing median. Two consecutive bad
                 * samples (a 2-frame intrusion) can no longer outvote three
                 * good ones; a real step is delayed one extra frame. */
                if (force_temporal ||
                    !s_fmap_init ||
                    s_fmap_prev[i] == DOF_FMAP_INVALID ||
                    s_fmap_h1[i] == DOF_FMAP_INVALID ||
                    s_fmap_h2[i] == DOF_FMAP_INVALID ||
                    s_fmap_h3[i] == DOF_FMAP_INVALID) {
                    s_fmap_prev[i]   = m;
                    s_fmap_h1[i]     = m;
                    s_fmap_h2[i]     = m;
                    s_fmap_h3[i]     = m;
                    s_fmap_smooth[i] = m;
                } else {
                    uint8_t w[5];
                    w[0] = m;
                    w[1] = s_fmap_prev[i];
                    w[2] = s_fmap_h1[i];
                    w[3] = s_fmap_h2[i];
                    w[4] = s_fmap_h3[i];
                    for (uint32_t a = 1u; a < 5u; ++a) {
                        uint8_t key = w[a];
                        uint32_t b = a;
                        while (b > 0u && w[b - 1u] > key) {
                            w[b] = w[b - 1u];
                            --b;
                        }
                        w[b] = key;
                    }
                    s_fmap_smooth[i] = w[2];
                    s_fmap_prev[i]   = s_fmap_h1[i];
                    s_fmap_h1[i]     = s_fmap_h2[i];
                    s_fmap_h2[i]     = s_fmap_h3[i];
                    s_fmap_h3[i]     = m;
                }
            } else if (!s_fmap_init ||
                s_fmap_prev[i] == DOF_FMAP_INVALID ||
                s_fmap_h1[i] == DOF_FMAP_INVALID) {
                s_fmap_prev[i]   = m;
                s_fmap_h1[i]     = m;
                s_fmap_smooth[i] = m;
            } else {
                uint8_t a = s_fmap_prev[i];
                uint8_t b = s_fmap_h1[i];
                uint8_t lo = (a < b) ? a : b;
                uint8_t hi = (a < b) ? b : a;
                s_fmap_smooth[i] = (m < lo) ? lo : ((m > hi) ? hi : m);
                s_fmap_prev[i]   = b;
                s_fmap_h1[i]     = m;
            }
            ++valid_cells;
        }
    }
    s_fmap_init = 1u;

    /* Stopped-down aperture / featureless scene: DFD outputs nothing. */
    if (valid_cells == 0)
        return;

    /* 3. Upsample, classify, and bound the draw cost. */
    s_band_geom_lo_q3 = lo_q3;
    s_band_geom_hi_q3 = hi_q3;
    s_band_geom_valid = 1u;
    dof_fmap_build();
    dof_fmap_classify(5, lo_q3, hi_q3);
    int32_t bands = 5;

    int32_t rects = dof_fmap_mesh(vp_w, vp_h, alpha, 0);
    if (rects > DOF_FMAP_MAX_RECTS) {
        dof_fmap_classify(3, lo_q3, hi_q3);
        bands = 3;
    }
    s_pipe_bands = (uint8_t)bands;

    /* Stabilise band boundaries, then recount (hysteresis can only reduce the
     * number of transitions, never increase it). In 3-band fallback it must
     * not restore the old 2/4 edge classes. */
    dof_fmap_hysteresis(lo_q3, hi_q3, bands);
    rects = dof_fmap_mesh(vp_w, vp_h, alpha, 0);

    if (rects <= DOF_FMAP_MAX_RECTS) {
        (void)dof_fmap_mesh(vp_w, vp_h, alpha, 1);
        s_band_valid = 1u;
        return;
    }

    rects = dof_fmap_rows(vp_w, vp_h, alpha, 0);
    if (rects <= DOF_FMAP_HARD_RECTS) {
        (void)dof_fmap_rows(vp_w, vp_h, alpha, 1);
        s_band_valid = 1u;
    }
}

static void dof_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (s_deinited || !s_enabled || !s_ui || !s_ui->gfx_fill_rrect)
        return;
    if (vp_w < 200 || vp_h < 160)
        return;

    dof_draw_focus_map(vp_w, vp_h);
}

static void dof_refresh_panel(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open() && s_ui->invalidate)
        s_ui->invalidate();
}

static void dof_set_enabled(void *ctx, int32_t v) {
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    if (!en) {
        /* Drop temporal/band history so re-enabling later starts clean. */
        s_lv_active    = 0u;
        s_band_valid   = 0u;
        s_last_pipe_ms = 0u;
    }
    if (s_cfg_ready && s_ui && s_hud_handle >= 0 && s_ui->set_hud_visible)
        (void)s_ui->set_hud_visible(s_hud_handle, en);
    dof_refresh_panel();
}

static void dof_set_fmap_mode(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 0, 1);
    s_fmap_init = 0u;
    s_fmap_params_dirty = 1u;
    s_last_pipe_ms = 0u;
    dof_refresh_panel();
}

static void dof_set_fmap_alpha(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 20, 90);
    dof_refresh_panel();
}

static void dof_set_fmap_anchor(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 3, 15);
    s_fmap_params_dirty = 1u;
    s_last_pipe_ms = 0u;
    dof_refresh_panel();
}

static void dof_set_fmap_tol(void *ctx, int32_t v) {
    *(int32_t *)ctx = dof_clamp_i32(v, 0, 4);
    s_fmap_params_dirty = 1u;
    s_last_pipe_ms = 0u;
    dof_refresh_panel();
}

static void dof_set_fmap_fine(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    s_fmap_init = 0u;
    s_fmap_params_dirty = 1u;
    s_last_pipe_ms = 0u;
    dof_refresh_panel();
}

static void dof_set_fmap_dof(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    s_fmap_params_dirty = 1u;
    s_last_pipe_ms = 0u;
    dof_refresh_panel();
}

static void dof_set_stable_mode(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
    dof_reset_temporal();
    dof_refresh_panel();
}

static void dof_on_deinit(void) {
    s_deinited  = 1u;
    s_cfg_ready = 0u;
    s5_dmb_sy(); /* publish the stop flag before returning to Core */
    /* The HUD is already gone before on_deinit on both paths: hot-unload runs
     * s5_ui_rollback_owner() first, and core_shutdown()/power-off run
     * s5_ui_shutdown() first. Calling set_hud_visible() here would invoke
     * ui_commit_now() -> s5_fw_commit_ui() after the renderer is closed. */
    s_hud_handle = S5_UI_INVALID_HANDLE;
}

static const char *const DOF_FMAP_MODE_LABELS[2] = {
    "五色 (近/合焦/远)", "仅合焦",
};

static const char *const DOF_FMAP_DOF_LABELS[2] = {
    "手动", "物理自动",
};

static int dof_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_ui  = (const S5UiSvc  *)ctx->query_service(S5_SVC_UI,  1u);
    if (!s_sys || !s_ui || !s_ui->register_hud || !s_ui->add_l1_tab)
        return -1;

    s_enabled     = 1;
    s_fmap_mode   = 0;
    s_fmap_alpha  = 60;
    s_fmap_anchor = DOF_FMAP_ANCHOR;
    s_fmap_tol    = 1;
    s_fmap_fine   = 1;
    s_fmap_dof    = 1;
    s_stable_mode = 0;
    s_fmap_init   = 0u;
    s_fmap_params_dirty = 0u;
    dof_gate_reset();
    dof_dedup_reset();
    s_band_valid  = 0u;
    s_lv_active   = 0u;
    s_last_pipe_ms = 0u;
    s_cfg_ready   = 0u;
    s_deinited    = 0u;
    s_hud_handle  = S5_UI_INVALID_HANDLE;

    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_W * DOF_FMAP_H; ++i) {
        s_fmap_hold[i] = DOF_FMAP_INVALID;
        s_fmap_age[i]  = 3u;
    }
    for (uint32_t i = 0u; i < (uint32_t)DOF_FMAP_OW * DOF_FMAP_OH; ++i)
        s_band_prev[i] = 0u;

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_DOFH,
        .name          = "DFD Focus Map HUD",
        .refresh_ms    = 100u,
        .ctx           = 0,
        .on_render     = dof_hud_render,
        .on_key        = 0,
    };
    s_hud_handle = s_ui->register_hud(&hud_spec);
    /* register_hud() already starts hidden (visible = 0); avoid a redundant
     * set_hud_visible() -> commit_ui() during registration. */
    if (s_hud_handle < 0) {
        dof_on_deinit();
        return -12;
    }

    S5UiHandle l1 = s_ui->add_l1_tab("焦点图", FOURCC_DOFH);
    if (l1 < 0) {
        dof_on_deinit();
        return -10;
    }

    static const S5UiItemSpec items[8] = {
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "显示焦点图",
            .ctx = &s_enabled, .get_val = dof_get_i32, .set_val = dof_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 21u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "焦点图模式",
            .enum_labels = DOF_FMAP_MODE_LABELS, .enum_count = 2u,
            .ctx = &s_fmap_mode, .get_val = dof_get_i32, .set_val = dof_set_fmap_mode,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 25u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "焦点图细化",
            .ctx = &s_fmap_fine, .get_val = dof_get_i32, .set_val = dof_set_fmap_fine,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 22u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "焦点图不透明度",
            .int_min = 20, .int_max = 90, .int_step = 5, .int_fast_step = 20, .int_unit = "%",
            .ctx = &s_fmap_alpha, .get_val = dof_get_i32, .set_val = dof_set_fmap_alpha,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 23u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "焦点图基准",
            /* Fast step must stay 1: the range is only 3..15 and a 3-step
             * lands on 3/6/9/12/15, so 8 (the calibrated focus plane) becomes
             * unreachable whenever the fast path is the one in use. */
            .int_min = 3, .int_max = 15, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_fmap_anchor, .get_val = dof_get_i32, .set_val = dof_set_fmap_anchor,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 24u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "合焦判定范围",
            /* Same reason as the anchor: fast step 4 only visits 0 and 4. */
            .int_min = 0, .int_max = 4, .int_step = 1, .int_fast_step = 1,
            .ctx = &s_fmap_tol, .get_val = dof_get_i32, .set_val = dof_set_fmap_tol,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 26u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "合焦范围来源",
            .enum_labels = DOF_FMAP_DOF_LABELS, .enum_count = 2u,
            .ctx = &s_fmap_dof, .get_val = dof_get_i32, .set_val = dof_set_fmap_dof,
        },
        {
            .plugin_fourcc = FOURCC_DOFH, .item_id = 27u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "稳定模式",
            .ctx = &s_stable_mode, .get_val = dof_get_i32, .set_val = dof_set_stable_mode,
        },
    };
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) {
            dof_on_deinit();
            return -11;
        }
    }

    s_sys->trace_push('O');
    if (s_sys->log_str)
        s_sys->log_str("[dofhud] DFD focus map ready (23x15 depth codes @0x08B317F8)\n");
    return 0;
}

static void dof_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    (void)reason;
    dof_on_deinit();
}

/* KV batch replay has finished: apply the persisted on/off state now instead
 * of showing the HUD for the whole boot path. */
static void dof_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    s_cfg_ready = 1u;
    /* HUD starts hidden; only an enabled persisted config needs a commit. */
    if (s_enabled && s_ui && s_hud_handle >= 0 && s_ui->set_hud_visible)
        (void)s_ui->set_hud_visible(s_hud_handle, 1);
}

static const S5PluginDesc g_dof_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "dofhud",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = dof_on_register,
    .on_config_ready = dof_on_config_ready,
    .on_deinit       = dof_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_dof_desc;
}

