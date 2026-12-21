/* Lumix DC-S5 (MC801 V2.90) Optical Lens Flare & Convolution Bloom Plugin: flare.s5p (ABI v3 / S5P3)
 *
 * Physically-inspired cinema optical flare engine combining:
 *   1. Decima-style Scene-Adaptive Auto-Exposure Luminance Metering (log-average L_avg)
 *      + Jimenez quadratic soft-knee highlight extraction + wide-radius sky-washout guard.
 *   2. 3-Core SMP 256x256 Chromatic 2D FFT Convolution Bloom (cached Hermitian real PSF
 *      spectra for Fraunhofer diffraction starbursts, 2:1 anamorphic oval bokeh, cross-screen
 *      glamour, vintage spherical veiling glare, and Pro-Mist / CineBloom atmospheric glow).
 *   3. Sculpted non-periodic 2-tier causal+anti-causal exponential IIR anamorphic streaks
 *      (full-frame-width cinema filaments with 0.0% wrap-around and chromatic tail dispersion).
 *   4. Decima / Chapman defocused multi-element optical ghosts & off-axis prismatic halo ring.
 *   5. Filmic highlight-preserving linear compositing + zero-mean 4x4 ordered Bayer dithering
 *      across full 24MP / 96MP High-Res NV16 & NV12 stills (Pass 1 cache -> Pass 2 zero-recompute).
 *
 * Zero-libc, zero-libm, strict FAT32 8.3 (flare.s5p), <=1 KiB function stack,
 * lazy 64B-aligned heap slab (~2.36 MiB allocated only while enabled),
 * strict lock hierarchy (never calls Core photo_* under s_render_lock),
 * non-blocking S5_DEINIT_POWER_OFF and full quiescence on S5_DEINIT_UNLOAD.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#ifndef S5_HOST_TEST
#include "s5_prof.h"
static inline uint32_t flr_tick_ms(void) { return s5_prof_tick_ms(); }
#else
static inline uint32_t flr_tick_ms(void) { return 0u; }
#endif
#include "common/s5_photo_cdu.h"
#include "common/s5_smp_pool.h"
#include "flare_inc/flare_engine.h"

#define FOURCC_FLAR   0x52414C46u /* "FLAR" */

/* ---- Static UI labels ---- */
static const char *const k_mode_lbl[FLR_MODE_COUNT] = {
    "电影宽银幕",
    "经典星芒",
    "Decima复合",
    "复古鬼影环",
    "柔焦圣光",
    "十字柔星",
};

static const char *const k_mode_exif[FLR_MODE_COUNT] = {
    "Anamorphic",
    "Starburst",
    "Decima",
    "GhostHalo",
    "DreamBloom",
    "CrossStar",
};

static const char *const k_tint_lbl[FLR_TINT_COUNT] = {
    "原色自然",
    "宽银幕蓝",
    "暖金电影",
    "青碧胶片",
    "霓虹紫红",
    "纯净冷银",
};

static const char *const k_ae_lbl[FLR_AE_COUNT] = {
    "关闭",
    "标准",
    "强",
};

static const char *const k_blades_lbl[4] = {
    "4线",
    "6线",
    "8线",
    "10线",
};

/* ---- SMP Job Dispatch Types ---- */
enum {
    FLR_JOB_EXTRACT   = 1u,
    FLR_JOB_PSF_FFT   = 2u,
    FLR_JOB_CONV_FFT  = 3u,
    FLR_JOB_GHOSTS    = 4u,
    FLR_JOB_COMPOSITE = 5u,
};

typedef struct {
    uint32_t     kind;
    FlrParams    params;
    FlrFramePlan plan;
    /* Current slice geometry */
    uint32_t     y_va;
    uint32_t     c_va;
    uint32_t     w;
    uint32_t     h;
    uint32_t     phys_h;
    uint32_t     ys;
    uint32_t     cs;
    uint32_t     row_span;
    uint32_t     phys_row0;
    uint32_t     phys_step;
    int          y_cached;
    int          c_cached;
    int          is_nv16;
} FlrSmpJob;

/* ---- Plugin Static State (~10 KiB .bss including 2x4 KiB SMP worker stacks) ---- */
static S5CoreApi        s_api_store;
static const S5CoreApi *s_api         = 0;
static S5PhotoHandle    s_photo_h     = S5_PHOTO_INVALID_HANDLE;
static FlrHeapSlab     *s_slab        = 0;
static S5CduLock        s_render_lock = { 0u, 0u };
static S5SmpPool        s_smp         __attribute__((aligned(64)));
static uint32_t         s_w_stk[2][1024] __attribute__((aligned(64))); /* 2 x 4 KiB pure-CPU stacks */
static FlrSmpJob        s_job;

static volatile uint8_t s_boot_ready  = 0u;
static volatile uint8_t s_deinit_flag = 0u;
static volatile uint8_t s_oom_flag    = 0u;

/* User settings (persisted via Core UI S5_UI_FLAG_PERSIST; guarded by seqlock s_cfg_seq) */
static volatile int32_t  s_enabled    = 0;
static volatile uint32_t s_cfg_seq    = 2u; /* Even = stable; odd = writer active */
static FlrParams         s_cfg = {
    .mode       = FLR_MODE_ANAMORPHIC,
    .intensity  = 100,
    .tint       = FLR_TINT_BLUE,
    .threshold  = 75,
    .auto_ae    = FLR_AE_STD,
    .spread     = 100,
    .blades_idx = 1, /* 6 rays */
    .angle_deg  = 0,
    .ghost_pct  = 75,
    .chroma_pct = 100,
};

/* Pass 1 -> Pass 2 cached optical field key (owned exclusively by CDU render callback) */
static uint8_t          s_cache_valid  = 0u;
static uint32_t         s_cache_y_va   = 0u;
static uint32_t         s_cache_c_va   = 0u;
static uint32_t         s_cache_w      = 0u;
static uint32_t         s_cache_phys_h = 0u;
static uint32_t         s_cache_gen    = 0u;
static FlrFramePlan     s_cache_plan;

/* Telemetry for LIVE UI status row */
static volatile uint32_t s_shots_done   = 0u;
static volatile uint32_t s_last_ms      = 0u;
static volatile uint32_t s_last_lavg_pc = 0u;
static volatile uint32_t s_last_thr_pc  = 0u;
/* Dedicated CDU-thread EXIF buffer (UI thread uses its own 48B local stack buffer!) */
static char              s_exif_buf[S5_PHOTO_EXIF_NOTE_MAX];

/* ---- Lock-Free Seqlock Helpers for s_cfg <-> s_cfg_seq ---- */
static void cfg_snapshot(FlrParams *out_p, uint32_t *out_gen) {
    for (uint32_t tries = 0u; tries < 64u; ++tries) {
        uint32_t seq1 = s_cfg_seq;
        if (seq1 & 1u) {
            s5_cpu_yield();
            continue;
        }
        s5_dmb_sy();
        FlrParams tmp = s_cfg;
        s5_dmb_sy();
        uint32_t seq2 = s_cfg_seq;
        if (seq1 == seq2) {
            *out_p = tmp;
            if (out_gen) *out_gen = seq1;
            return;
        }
    }
    *out_p = s_cfg;
    if (out_gen) *out_gen = s_cfg_seq & ~1u;
}

/* ---- Minimal Zero-libc String Formatting Helpers ---- */
static void str_append(char *dst, uint32_t *pos, uint32_t cap, const char *src) {
    if (!dst || !pos || !src || cap == 0u) return;
    while (*src && (*pos + 1u) < cap) {
        dst[(*pos)++] = *src++;
    }
    dst[*pos] = '\0';
}

static void str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t val) {
    char tmp[12];
    uint32_t n = 0u;
    if (val == 0u) {
        tmp[n++] = '0';
    } else {
        while (val > 0u && n < 12u) {
            tmp[n++] = (char)('0' + (val % 10u));
            val /= 10u;
        }
    }
    while (n > 0u && (*pos + 1u) < cap) {
        dst[(*pos)++] = tmp[--n];
    }
    if (cap > 0u) dst[*pos] = '\0';
}

static void format_exif_note(const FlrParams *cfg, char *buf, uint32_t cap) {
    uint32_t p = 0u;
    if (!cfg || !buf || cap == 0u) return;
    buf[0] = '\0';
    int32_t m = cfg->mode;
    if (m < 0 || m >= FLR_MODE_COUNT) m = 0;
    str_append(buf, &p, cap, "Flare ");
    str_append(buf, &p, cap, k_mode_exif[m]);
    if (m == FLR_MODE_STARBURST || m == FLR_MODE_CROSS) {
        int32_t bi = cfg->blades_idx;
        if (bi < 0 || bi > 3) bi = 1;
        str_append_u32(buf, &p, cap, k_flr_blade_rays[bi]);
    }
    str_append(buf, &p, cap, " ");
    str_append_u32(buf, &p, cap, (cfg->intensity > 0) ? (uint32_t)cfg->intensity : 0u);
    str_append(buf, &p, cap, "%");
}

/* MUST be called OUTSIDE s_render_lock (acquires Core s_cdu_lock internally!) */
static void sync_exif_note_unlocked(void) {
    if (!s_api || !s_api->photo_set_exif || s_photo_h == S5_PHOTO_INVALID_HANDLE)
        return;
    if (s_enabled && !s_deinit_flag) {
        FlrParams snap;
        char note[S5_PHOTO_EXIF_NOTE_MAX];
        cfg_snapshot(&snap, 0);
        format_exif_note(&snap, note, (uint32_t)sizeof(note));
        (void)s_api->photo_set_exif(s_photo_h, note);
    } else {
        (void)s_api->photo_set_exif(s_photo_h, 0);
    }
}

/* ---- Lazy Heap Slab Allocation & Release (Must Hold s_render_lock) ---- */
static int flare_ensure_slab_locked(void) {
    if (s_slab) return 0;
    if (!s_api || !s_api->heap_alloc) return -1;
    void *mem = s_api->heap_alloc((uint32_t)sizeof(FlrHeapSlab), 64u);
    if (!mem) {
        S5_API_LOG(s_api, "[flare] heap_alloc failed (OOM)\n");
        return -1;
    }
    s_slab = (FlrHeapSlab *)mem;
    flr_slab_init(s_slab);
    s_cache_valid = 0u;
    return 0;
}

static void flare_free_slab_locked(void) {
    if (s_slab && s_api && s_api->heap_free) {
        s_api->heap_free(s_slab);
    }
    s_slab = 0;
    s_cache_valid = 0u;
}

/* ---- 3-Core SMP Worker Callback ---- */
static void flare_smp_worker(void *user_ctx, uint32_t u0, uint32_t u1, uint32_t worker_idx) {
    (void)worker_idx;
    FlrSmpJob *j = (FlrSmpJob *)user_ctx;
    FlrHeapSlab *s = s_slab;
    if (!j || !s || s_deinit_flag) return;

    if (j->kind == FLR_JOB_EXTRACT) {
        if (j->y_cached || j->c_cached) {
            uint32_t prev_sy = 0xFFFFFFFFu;
            for (uint32_t gy = u0; gy < u1; ++gy) {
                for (uint32_t sub = 0u; sub < 2u; ++sub) {
                    uint32_t sy = ((gy * 2u + sub) * j->h) / (j->plan.gh * 2u);
                    if (sy >= j->h) sy = j->h - 1u;
                    if (sy != prev_sy) {
                        uint32_t cy = j->is_nv16 ? sy : (sy >> 1);
                        s5_cdu_row_inv(s_api,
                                       j->y_va + sy * j->ys,
                                       j->c_va + cy * j->cs,
                                       j->row_span, j->y_cached, j->c_cached);
                        prev_sy = sy;
                    }
                }
            }
        }
        flr_extract_band(s,
                         (const uint8_t *)(uintptr_t)j->y_va,
                         (const uint8_t *)(uintptr_t)j->c_va,
                         j->w, j->h, j->ys, j->cs,
                         j->is_nv16, j->plan.gw, j->plan.gh,
                         u0, u1);
    } else if (j->kind == FLR_JOB_PSF_FFT) {
        for (uint32_t ch = u0; ch < u1; ++ch) {
            if (ch < 3u && !s_deinit_flag)
                flr_synth_psf_channel(s, ch, j->plan.gw, j->plan.gh, &j->params);
        }
    } else if (j->kind == FLR_JOB_CONV_FFT) {
        for (uint32_t ch = u0; ch < u1; ++ch) {
            if (ch < 3u && !s_deinit_flag) {
                flr_fft_convolve_channel(s, ch, j->plan.gw, j->plan.gh);
                flr_add_anamorphic_streak_channel(s, ch, j->plan.gw, j->plan.gh, &j->params);
            }
        }
    } else if (j->kind == FLR_JOB_GHOSTS) {
        flr_render_ghosts_band(s, j->plan.gw, j->plan.gh, &j->params, u0, u1);
    } else if (j->kind == FLR_JOB_COMPOSITE) {
        if (j->y_cached || j->c_cached) {
            for (uint32_t r = u0; r < u1; ++r) {
                uint32_t cy = j->is_nv16 ? r : (r >> 1);
                int inv_c = j->c_cached && (j->is_nv16 || ((r & 1u) == 0u) || (r == u0));
                s5_cdu_row_inv(s_api,
                               j->y_va + r * j->ys,
                               j->c_va + cy * j->cs,
                               j->row_span, j->y_cached, inv_c);
            }
        }

        flr_composite_rows(s, &j->plan,
                           (uint8_t *)(uintptr_t)j->y_va,
                           (uint8_t *)(uintptr_t)j->c_va,
                           j->w, j->phys_h, j->ys, j->cs,
                           j->phys_row0, j->phys_step,
                           j->is_nv16, u0, u1);

        if (j->y_cached || j->c_cached) {
            for (uint32_t r = u0; r < u1; ++r) {
                uint32_t cy = j->is_nv16 ? r : (r >> 1);
                /* Clean shared NV12 chroma row once per pair (on even row or strip start) */
                int cln_c = j->c_cached && (j->is_nv16 || ((r & 1u) == 0u) || (r == u0));
                s5_cdu_row_clean(s_api,
                                 j->y_va + r * j->ys,
                                 j->c_va + cy * j->cs,
                                 j->row_span, j->y_cached, cln_c);
            }
            s5_dsb_sy();
        }
    }
}

static void flare_smp_dispatch(uint32_t kind, uint32_t total, uint32_t chunk, uint32_t min_smp) {
    if (s_deinit_flag || total == 0u) return;
    s_job.kind = kind;
    s5_smp_pool_run(&s_smp, 1, total, chunk, min_smp, flare_smp_worker, &s_job, 0);
}

static uint8_t flare_resolve_cs(uint8_t photo_style) {
    if (s5_photo_style_is_vlog(photo_style)) return FLR_CS_VLOG;
    if (s5_photo_style_is_hlg(photo_style))  return FLR_CS_HLG;
    return FLR_CS_SRGB;
}

/* ============================================================================
 * Core Photo Pipeline Callback (S5CoreApi::photo_register)
 *
 * Lock hierarchy: Core holds s_cdu_lock before calling us; we acquire s_render_lock
 * strictly inside. No code path ever acquires Core s_cdu_lock while holding s_render_lock!
 * ============================================================================ */

static void flare_on_photo_pass(void *ctx, S5PhotoPass *pass) {
    (void)ctx;
    if (!pass || !s_enabled || s_deinit_flag || !s_slab)
        return;
    if (pass->w < 1024u || pass->h < 16u || pass->phys_h < 64u ||
        pass->slice_count == 0u || pass->slices[0].h == 0u)
        return;

    s5_cdu_lock_acquire(&s_render_lock, s_api);
    if (!s_enabled || s_deinit_flag || !s_slab) {
        s5_cdu_lock_release(&s_render_lock);
        return;
    }

    uint32_t t0 = flr_tick_ms();
    uint8_t cs = flare_resolve_cs(pass->photo_style);
    flr_ensure_tf(s_slab, cs);

    /* Atomically snapshot configuration & generation under seqlock */
    uint32_t cur_gen = 0u;
    cfg_snapshot(&s_job.params, &cur_gen);

    /* Real DC-S5 24MP pure-JPEG Pass 1 (MCU-8 up: e.g. 1336*3 = 4008) vs Pass 2 (4000)
     * differs by up to skip_step*16 rows; match within tolerance & reuse s_cache_phys_h
     * so Phase 0 and Phase 1..k-1 share identical vertical optical scale_y! */
    int32_t dh = (int32_t)s_cache_phys_h - (int32_t)pass->phys_h;
    if (dh < 0) dh = -dh;
    uint32_t tol = ((pass->skip_step > 1u) ? (uint32_t)pass->skip_step : 1u) * 16u;

    int cache_hit = (pass->action == S5_PHOTO_ACT_BAKE_REMAINDER &&
                     s_cache_valid &&
                     s_cache_y_va == pass->y_va &&
                     s_cache_c_va == pass->c_va &&
                     s_cache_w == pass->w &&
                     (uint32_t)dh <= tol &&
                     s_cache_gen == cur_gen &&
                     s_cache_plan.cs == cs);

    uint32_t eff_phys_h = pass->phys_h;
    if (cache_hit) {
        s_job.plan = s_cache_plan;
        eff_phys_h = s_cache_phys_h;
    } else {
        s_job.plan.cs = cs;
        flr_compute_grid(pass->w, pass->phys_h, &s_job.plan.gw, &s_job.plan.gh);
        s_job.plan.pad_x = FLR_FFT_N - s_job.plan.gw;
        s_job.plan.pad_y = FLR_FFT_N - s_job.plan.gh;

        /* Stage 1: Extract downsampled linear frame from ungraded slice 0 */
        const S5PhotoSlice *ex = &pass->slices[0];
        s_job.y_va     = ex->y_va;
        s_job.c_va     = ex->c_va;
        s_job.w        = pass->w;
        s_job.h        = ex->h;
        s_job.phys_h   = pass->phys_h;
        s_job.ys       = ex->ys;
        s_job.cs       = ex->cs;
        s_job.row_span = pass->row_span;
        s_job.y_cached = (int)pass->y_cached;
        s_job.c_cached = (int)pass->c_cached;
        s_job.is_nv16  = (int)pass->is_nv16;

        flare_smp_dispatch(FLR_JOB_EXTRACT, s_job.plan.gh, 16u, 32u);
        if (s_deinit_flag) goto abort_deinit;

        flr_meter_and_threshold(s_slab, &s_job.plan, &s_job.params);

        /* Stage 2A: Synthesize & FFT chromatic 3-channel PSF only when dirty (burst cache!) */
        if (!flr_psf_key_matches(&s_slab->psf_key, s_job.plan.gw, s_job.plan.gh, &s_job.params)) {
            flare_smp_dispatch(FLR_JOB_PSF_FFT, 3u, 1u, 2u);
            if (s_deinit_flag) goto abort_deinit;
            s_slab->psf_key.valid      = 1u;
            s_slab->psf_key.gw         = s_job.plan.gw;
            s_slab->psf_key.gh         = s_job.plan.gh;
            s_slab->psf_key.mode       = s_job.params.mode;
            s_slab->psf_key.tint       = s_job.params.tint;
            s_slab->psf_key.spread     = s_job.params.spread;
            s_slab->psf_key.blades_idx = s_job.params.blades_idx;
            s_slab->psf_key.angle_deg  = s_job.params.angle_deg;
            s_slab->psf_key.chroma_pct = s_job.params.chroma_pct;
        }

        /* Stage 2B: 3-Core SMP 256x256 2D FFT Convolution + Sculpted Anamorphic Streak */
        flare_smp_dispatch(FLR_JOB_CONV_FFT, 3u, 1u, 2u);
        if (s_deinit_flag) goto abort_deinit;

        /* Stage 3: Decima Defocused Multi-Element Optical Ghosts & Prismatic Halo Ring */
        if (s_job.params.ghost_pct > 0) {
            flr_prepare_ghost_source(s_slab, s_job.plan.gw, s_job.plan.gh);
            flare_smp_dispatch(FLR_JOB_GHOSTS, s_job.plan.gh, 16u, 32u);
            if (s_deinit_flag) goto abort_deinit;
        }

        s_cache_y_va   = pass->y_va;
        s_cache_c_va   = pass->c_va;
        s_cache_w      = pass->w;
        s_cache_phys_h = pass->phys_h;
        s_cache_gen    = cur_gen;
        s_cache_plan   = s_job.plan;
        s_cache_valid  = 1u;

        s_last_lavg_pc = (uint32_t)(s_job.plan.luma_avg * 100.0f + 0.5f);
        s_last_thr_pc  = (uint32_t)(s_job.plan.eff_thresh * 100.0f + 0.5f);
    }

    /* Stage 4: Full-Res SMP Filmic Compositing + 4x4 Ordered Bayer Dithering */
    s_job.w        = pass->w;
    s_job.phys_h   = eff_phys_h;
    s_job.row_span = pass->row_span;
    s_job.y_cached = (int)pass->y_cached;
    s_job.c_cached = (int)pass->c_cached;
    s_job.is_nv16  = (int)pass->is_nv16;

    for (uint32_t si = 0u; si < pass->slice_count; ++si) {
        const S5PhotoSlice *sl = &pass->slices[si];
        if (sl->h == 0u) continue;
        s_job.y_va      = sl->y_va;
        s_job.c_va      = sl->c_va;
        s_job.h         = sl->h;
        s_job.ys        = sl->ys;
        s_job.cs        = sl->cs;
        s_job.phys_row0 = sl->phys_row0;
        s_job.phys_step = sl->phys_step;
        /* Chunk = 16 rows (always even -> 100% disjoint NV12 chroma pairs across cores!) */
        flare_smp_dispatch(FLR_JOB_COMPOSITE, sl->h, 16u, 48u);
        if (s_deinit_flag) goto abort_deinit;
    }

    if (!pass->decimated)
        s_shots_done++;
    s_last_ms = flr_tick_ms() - t0;

    if (pass->set_exif) {
        format_exif_note(&s_job.params, s_exif_buf, (uint32_t)sizeof(s_exif_buf));
        pass->set_exif(pass, s_exif_buf);
    }

    s5_cdu_lock_release(&s_render_lock);

    pass->modified        = 1u;
    pass->touched_partial = 0u;
    return;

abort_deinit:
    s_cache_valid = 0u;
    s5_cdu_lock_release(&s_render_lock);
}

/* ============================================================================
 * UI Getters / Setters / Telemetry
 * ============================================================================ */

static void flare_apply_enabled(int en) {
    if (s_deinit_flag)
        return;

    if (en) {
        /* 1. Allocate slab under s_render_lock (NO Core photo_* calls inside!) */
        s5_cdu_lock_acquire(&s_render_lock, s_api);
        int rc = (!s_deinit_flag) ? flare_ensure_slab_locked() : -1;
        s5_cdu_lock_release(&s_render_lock);

        /* 2. Update Core photo pipeline & EXIF strictly OUTSIDE s_render_lock (prevents AB-BA!) */
        if (rc == 0 && !s_deinit_flag) {
            s_oom_flag = 0u;
            s_enabled  = 1;
            s5_dsb_sy();
            if (s_api && s_api->photo_set_active && s_photo_h != S5_PHOTO_INVALID_HANDLE)
                (void)s_api->photo_set_active(s_photo_h, 1);
            if (s_api && s_api->photo_notify_cfg_changed && s_photo_h != S5_PHOTO_INVALID_HANDLE)
                s_api->photo_notify_cfg_changed(s_photo_h);
            sync_exif_note_unlocked();
        } else {
            s_oom_flag = (!s_deinit_flag && rc != 0) ? 1u : 0u;
            s_enabled  = 0;
            s5_dsb_sy();
            if (s_api && s_api->photo_set_active && s_photo_h != S5_PHOTO_INVALID_HANDLE)
                (void)s_api->photo_set_active(s_photo_h, 0);
            sync_exif_note_unlocked();
            if (s_oom_flag && s_boot_ready && s_api && s_api->ui_toast)
                s_api->ui_toast("光学光斑: 内存不足", 1500u);
        }
    } else {
        /* 1. Disable & deactivate OUTSIDE s_render_lock -> photo_set_active(0) acquires Core
         *    s_cdu_lock, guaranteeing any in-flight flare_on_photo_pass() has fully exited! */
        s_oom_flag = 0u;
        s_enabled  = 0;
        s5_dsb_sy();
        if (s_api && s_api->photo_set_active && s_photo_h != S5_PHOTO_INVALID_HANDLE)
            (void)s_api->photo_set_active(s_photo_h, 0);
        sync_exif_note_unlocked();

        /* 2. Now safely free heap slab under s_render_lock */
        s5_cdu_lock_acquire(&s_render_lock, s_api);
        flare_free_slab_locked();
        s5_cdu_lock_release(&s_render_lock);
    }
}

static int32_t ui_get_i32(void *ctx) {
    return ctx ? *(const volatile int32_t *)ctx : 0;
}

static void ui_set_enabled(void *ctx, int32_t val) {
    (void)ctx;
    int en = (val != 0) ? 1 : 0;
    if (!s_boot_ready) {
        /* Boot KV replay: defer heap allocation until on_config_ready() */
        s_enabled = en;
        return;
    }
    flare_apply_enabled(en);
}

static void on_cfg_mutated_after_seq(void) {
    if (s_boot_ready && s_enabled && !s_deinit_flag &&
        s_api && s_photo_h != S5_PHOTO_INVALID_HANDLE) {
        if (s_api->photo_notify_cfg_changed)
            s_api->photo_notify_cfg_changed(s_photo_h);
        sync_exif_note_unlocked();
    }
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

#define FLR_DEF_CFG_SETTER(fn_name, field, lo, hi) \
static void fn_name(void *ctx, int32_t v) {        \
    (void)ctx;                                     \
    s_cfg_seq++;                                   \
    s5_dmb_sy();                                   \
    s_cfg.field = clamp_i32(v, (lo), (hi));        \
    s5_dmb_sy();                                   \
    s_cfg_seq++;                                   \
    on_cfg_mutated_after_seq();                    \
}

FLR_DEF_CFG_SETTER(ui_set_mode,      mode,       0,  FLR_MODE_COUNT - 1)
FLR_DEF_CFG_SETTER(ui_set_intensity, intensity, 10,  200)
FLR_DEF_CFG_SETTER(ui_set_tint,      tint,       0,  FLR_TINT_COUNT - 1)
FLR_DEF_CFG_SETTER(ui_set_threshold, threshold, 50,   95)
FLR_DEF_CFG_SETTER(ui_set_auto_ae,   auto_ae,    0,  FLR_AE_COUNT - 1)
FLR_DEF_CFG_SETTER(ui_set_spread,    spread,    40,  180)
FLR_DEF_CFG_SETTER(ui_set_blades,    blades_idx, 0,    3)
FLR_DEF_CFG_SETTER(ui_set_angle,     angle_deg,  0,   75)
FLR_DEF_CFG_SETTER(ui_set_ghost,     ghost_pct,  0,  150)
FLR_DEF_CFG_SETTER(ui_set_chroma,    chroma_pct, 0,  150)

static void ui_format_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t p = 0u;
    if (!buf || max_len == 0u) return;
    buf[0] = '\0';
    if (s_oom_flag) {
        str_append(buf, &p, max_len, "内存不足");
        return;
    }
    if (!s_enabled) {
        str_append(buf, &p, max_len, "已关闭 (0 B)");
        return;
    }
    if (!s_slab) {
        str_append(buf, &p, max_len, "未初始化");
        return;
    }
    if (s_shots_done == 0u) {
        str_append(buf, &p, max_len, "就绪 (等待拍摄)");
        return;
    }
    str_append_u32(buf, &p, max_len, s_shots_done);
    str_append(buf, &p, max_len, "张 ");
    str_append_u32(buf, &p, max_len, s_last_ms);
    str_append(buf, &p, max_len, "ms L=");
    str_append_u32(buf, &p, max_len, s_last_lavg_pc);
    str_append(buf, &p, max_len, "% T=");
    str_append_u32(buf, &p, max_len, s_last_thr_pc);
    str_append(buf, &p, max_len, "%");
}

/* ============================================================================
 * ABI v3 3-Stage Plugin Lifecycle (on_register / on_config_ready / on_deinit)
 * ============================================================================ */

static void flare_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;

    /* 1. Immediately signal stop + abort active SMP chunks + full barrier */
    s_deinit_flag       = 1u;
    s_enabled           = 0;
    s_smp.shutting_down = 1u;
    s_smp.running       = 0u;
    s5_dsb_sy();

    if (reason == S5_DEINIT_POWER_OFF) {
        /* Strictly non-blocking dram_sleep teardown: ZERO yield_ms, ZERO unbounded locks,
         * ZERO heap_free (Core calls s5_photo_shutdown_poweroff & s5_heap_shutdown_poweroff next).
         * Bounded spin lets any in-flight SMP chunk finish before DRAM is returned! */
        for (uint32_t sp = 0u;
             (s_smp.run_in_flight != 0u || s_smp.active_mask != 0u) && sp < 65536u;
             ++sp) {
            s5_cpu_yield();
            s5_dmb_sy();
        }
        s_photo_h     = S5_PHOTO_INVALID_HANDLE;
        s_slab        = 0;
        s_cache_valid = 0u;
        return;
    }

    /* S5_DEINIT_UNLOAD: full quiescence before Core zeroes plugin arena & frees heap */
    /* 2. Detach from Core photo pipeline OUTSIDE s_render_lock (drains CDU callback!) */
    if (s_photo_h != S5_PHOTO_INVALID_HANDLE && s_api) {
        if (s_api->photo_set_active)
            (void)s_api->photo_set_active(s_photo_h, 0);
        if (s_api->photo_unregister)
            (void)s_api->photo_unregister(s_photo_h);
        s_photo_h = S5_PHOTO_INVALID_HANDLE;
    }

    /* 3. Drain SMP worker pool and ONLY free s_slab if 100% quiescent! */
    s5_cdu_lock_acquire(&s_render_lock, s_api);
    int smp_rc = s5_smp_pool_shutdown(&s_smp, s_api);
    if (smp_rc == 0) {
        flare_free_slab_locked();
    } else {
        S5_API_LOG(s_api, "[flare] WARN: SMP shutdown timeout; retaining heap slab\n");
    }
    s5_cdu_lock_release(&s_render_lock);
}

static int flare_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api         = api;
    s_deinit_flag = 0u;
    s_boot_ready  = 0u;
    s_oom_flag    = 0u;
    s_slab        = 0;
    s_cache_valid = 0u;
    s_photo_h     = S5_PHOTO_INVALID_HANDLE;
    s_render_lock.next = 0u;
    s_render_lock.now  = 0u;
    s_cfg_seq          = 2u;

    s5_smp_pool_init(&s_smp, s_w_stk, (uint32_t)sizeof(s_w_stk[0]), 4u);

    if (!api->photo_register || !api->photo_unregister || !api->photo_set_active ||
        !api->ui_add_l1_tab || !api->ui_register_item)
        return -2;

    static const S5PhotoEffectSpec photo_spec = {
        .plugin_fourcc = FOURCC_FLAR,
        .flags         = S5_PHOTO_FLAG_DECIMATED_NV16 | S5_PHOTO_FLAG_NV12 |
                         S5_PHOTO_FLAG_96MP_JPEG | S5_PHOTO_FLAG_HIGHRES_JPEG,
        .min_w         = 1024u,
        .min_h         = 512u,
        .ctx           = 0,
        .process       = flare_on_photo_pass,
        .on_exif       = 0,
    };
    s_photo_h = api->photo_register(&photo_spec);
    if (s_photo_h == S5_PHOTO_INVALID_HANDLE)
        return -2;
    (void)api->photo_set_active(s_photo_h, 0);

    int err = 0;
    S5UiHandle tab = api->ui_add_l1_tab("光学光斑", FOURCC_FLAR);
    if (tab < 0) { err = -3; goto fail; }

    static const S5UiItemSpec it_en = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 1u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "启用光学光斑",
        .ctx = (void *)&s_enabled, .get_val = ui_get_i32, .set_val = ui_set_enabled,
    };
    static const S5UiItemSpec it_mode = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 2u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "光斑模式",
        .enum_count = FLR_MODE_COUNT, .enum_labels = k_mode_lbl,
        .ctx = (void *)&s_cfg.mode, .get_val = ui_get_i32, .set_val = ui_set_mode,
    };
    static const S5UiItemSpec it_int = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 3u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "光斑强度",
        .int_min = 10, .int_max = 200, .int_step = 10, .int_fast_step = 30, .int_unit = "%",
        .ctx = (void *)&s_cfg.intensity, .get_val = ui_get_i32, .set_val = ui_set_intensity,
    };
    static const S5UiItemSpec it_tint = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 4u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "镀膜色调",
        .enum_count = FLR_TINT_COUNT, .enum_labels = k_tint_lbl,
        .ctx = (void *)&s_cfg.tint, .get_val = ui_get_i32, .set_val = ui_set_tint,
    };
    static const S5UiItemSpec it_thr = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 5u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "高光阈值",
        .int_min = 50, .int_max = 95, .int_step = 5, .int_fast_step = 15, .int_unit = "%",
        .ctx = (void *)&s_cfg.threshold, .get_val = ui_get_i32, .set_val = ui_set_threshold,
    };
    static const S5UiItemSpec it_ae = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 6u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "场景亮度自适应",
        .enum_count = FLR_AE_COUNT, .enum_labels = k_ae_lbl,
        .ctx = (void *)&s_cfg.auto_ae, .get_val = ui_get_i32, .set_val = ui_set_auto_ae,
    };
    static const S5UiItemSpec it_spr = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 7u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "光斑扩散范围",
        .int_min = 40, .int_max = 180, .int_step = 10, .int_fast_step = 30, .int_unit = "%",
        .ctx = (void *)&s_cfg.spread, .get_val = ui_get_i32, .set_val = ui_set_spread,
    };
    static const S5UiItemSpec it_bld = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 8u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "星芒线数",
        .enum_count = 4u, .enum_labels = k_blades_lbl,
        .ctx = (void *)&s_cfg.blades_idx, .get_val = ui_get_i32, .set_val = ui_set_blades,
    };
    static const S5UiItemSpec it_ang = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 9u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "星芒旋转角度",
        .int_min = 0, .int_max = 75, .int_step = 15, .int_fast_step = 30, .int_unit = "°",
        .ctx = (void *)&s_cfg.angle_deg, .get_val = ui_get_i32, .set_val = ui_set_angle,
    };
    static const S5UiItemSpec it_gh = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 10u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "鬼影与光环",
        .int_min = 0, .int_max = 150, .int_step = 15, .int_fast_step = 45, .int_unit = "%",
        .ctx = (void *)&s_cfg.ghost_pct, .get_val = ui_get_i32, .set_val = ui_set_ghost,
    };
    static const S5UiItemSpec it_ch = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 11u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "光学色散强度",
        .int_min = 0, .int_max = 150, .int_step = 25, .int_fast_step = 50, .int_unit = "%",
        .ctx = (void *)&s_cfg.chroma_pct, .get_val = ui_get_i32, .set_val = ui_set_chroma,
    };
    static const S5UiItemSpec it_st = {
        .plugin_fourcc = FOURCC_FLAR, .item_id = 12u, .kind = S5_UI_INFO,
        .flags = S5_UI_FLAG_LIVE, .refresh_ms = 500u,
        .label = "运行状态",
        .format_val = ui_format_status,
    };

    static const S5UiItemSpec *const items[12] = {
        &it_en, &it_mode, &it_int, &it_tint, &it_thr, &it_ae,
        &it_spr, &it_bld, &it_ang, &it_gh, &it_ch, &it_st,
    };
    for (uint32_t i = 0u; i < 12u; ++i) {
        if (api->ui_register_item(tab, items[i]) < 0) {
            err = -4 - (int)i;
            goto fail;
        }
    }

    S5_API_LOG(api, "[flare] ABI v3 Optical Flare & 2D-FFT Convolution Bloom registered\n");
    return 0;

fail:
    if (s_photo_h != S5_PHOTO_INVALID_HANDLE && api->photo_unregister) {
        (void)api->photo_unregister(s_photo_h);
        s_photo_h = S5_PHOTO_INVALID_HANDLE;
    }
    return err;
}

static void flare_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    s_boot_ready = 1u;
    if (s_enabled && !s_deinit_flag) {
        flare_apply_enabled(1);
    }
}

static const S5PluginDesc g_flare_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "flare",
    .flags           = 0u,
    .on_register     = flare_on_register,
    .on_config_ready = flare_on_config_ready,
    .on_deinit       = flare_on_deinit,
};

#ifndef S5_HOST_TEST
__attribute__((section(".text.s5_plugin_entry")))
#endif
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_flare_desc;
}
