/* Host Unit Tests for Luminol Optical Lens Flare & 2D-FFT Convolution Bloom (flare.s5p)
 *
 * Covers pure optical/FFT math, NV12 even/odd chroma parity, NaN/Inf/degenerate bounds,
 * lock-order AB-BA assertion, non-blocking POWER_OFF contract, OOM rollback & toast,
 * and full plugins/flare.c ABI v3 lifecycle under ASan + UBSan.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <assert.h>

#include "flare.c"

/* ---- Mock Core Services with Automated AB-BA Lock-Order Assertions ---- */
static uint32_t g_mock_heap_allocs = 0u;
static uint32_t g_mock_heap_frees  = 0u;
static int      g_mock_heap_fail   = 0;
static int      g_mock_photo_reg   = 0;
static int      g_mock_photo_act   = 0;
static uint32_t g_mock_cfg_notifies = 0u;
static uint32_t g_mock_toasts      = 0u;
static char     g_mock_exif[64];
static uint32_t g_mock_ui_items    = 0u;
static S5UiItemSpec g_mock_items[16];
static S5PhotoEffectSpec g_mock_photo_spec;

static void assert_render_lock_not_held(void) {
    /* Programmatically enforces P0-1: Core s_cdu_lock paths MUST NEVER be called
     * while plugin holds s_render_lock! */
    assert(s_render_lock.next == s_render_lock.now);
}

static void *mock_heap_alloc(uint32_t size, uint32_t align) {
    (void)align;
    if (g_mock_heap_fail) return NULL;
    g_mock_heap_allocs++;
    return calloc(1u, size);
}

static void mock_heap_free(void *ptr) {
    if (!ptr) return;
    g_mock_heap_frees++;
    free(ptr);
}

static S5PhotoHandle mock_photo_register(const S5PhotoEffectSpec *spec) {
    assert_render_lock_not_held();
    g_mock_photo_reg = 1;
    g_mock_photo_spec = *spec;
    return 1;
}

static int mock_photo_unregister(S5PhotoHandle h) {
    assert_render_lock_not_held();
    assert(h == 1);
    g_mock_photo_reg = 0;
    g_mock_photo_act = 0;
    return 0;
}

static int mock_photo_set_active(S5PhotoHandle h, int active) {
    assert_render_lock_not_held();
    assert(h == 1);
    g_mock_photo_act = active ? 1 : 0;
    return 0;
}

static void mock_photo_notify_cfg(S5PhotoHandle h) {
    assert_render_lock_not_held();
    assert(h == 1);
    g_mock_cfg_notifies++;
}

static int mock_photo_set_exif(S5PhotoHandle h, const char *note) {
    assert_render_lock_not_held();
    assert(h == 1);
    if (note) {
        strncpy(g_mock_exif, note, sizeof(g_mock_exif) - 1u);
        g_mock_exif[sizeof(g_mock_exif) - 1u] = '\0';
    } else {
        g_mock_exif[0] = '\0';
    }
    return 0;
}

static S5UiHandle mock_ui_add_l1_tab(const char *title, uint32_t fourcc) {
    assert(title != NULL && fourcc == FOURCC_FLAR);
    return 10;
}

static S5UiHandle mock_ui_register_item(S5UiHandle page, const S5UiItemSpec *spec) {
    assert(page == 10 && spec != NULL);
    assert(g_mock_ui_items < 16u);
    g_mock_items[g_mock_ui_items] = *spec;
    return (S5UiHandle)(100 + g_mock_ui_items++);
}

static void mock_ui_toast(const char *msg, uint16_t ms) {
    (void)msg; (void)ms;
    g_mock_toasts++;
}

static void mock_log_str(const char *s) { (void)s; }
static void mock_yield_ms(uint32_t ms)  { (void)ms; }

static S5SysSvc   g_sys_svc   = { .version = 1u, .struct_size = sizeof(S5SysSvc),   .log_str = mock_log_str, .yield_ms = mock_yield_ms };
static S5HookSvc  g_hook_svc  = { .version = 1u, .struct_size = sizeof(S5HookSvc) };
static S5HeapSvc  g_heap_svc  = { .version = 1u, .struct_size = sizeof(S5HeapSvc),  .alloc = mock_heap_alloc, .free = mock_heap_free };
static S5UiSvc    g_ui_svc    = { .version = 1u, .struct_size = sizeof(S5UiSvc),    .add_l1_tab = mock_ui_add_l1_tab, .register_item = mock_ui_register_item, .toast = mock_ui_toast };
static S5PhotoSvc g_photo_svc = {
    .version = 1u, .struct_size = sizeof(S5PhotoSvc),
    .register_effect = mock_photo_register,
    .unregister_effect = mock_photo_unregister,
    .set_active = mock_photo_set_active,
    .notify_cfg_changed = mock_photo_notify_cfg,
    .set_exif = mock_photo_set_exif,
};

static const void *mock_query_service(uint32_t fourcc, uint32_t min_ver) {
    (void)min_ver;
    if (fourcc == S5_SVC_SYS)   return &g_sys_svc;
    if (fourcc == S5_SVC_HOOK)  return &g_hook_svc;
    if (fourcc == S5_SVC_HEAP)  return &g_heap_svc;
    if (fourcc == S5_SVC_UI)    return &g_ui_svc;
    if (fourcc == S5_SVC_PHOTO) return &g_photo_svc;
    return NULL;
}

/* ---- Test 1: Zero-Libm Math, NaN/Inf Safety & Transfer Functions ---- */
static void test_math_and_tf(void) {
    double max_sin = 0.0, max_cos = 0.0, max_exp = 0.0, max_log2 = 0.0;
    for (int i = -360; i <= 360; i += 7) {
        float x = (float)i * (FLR_PI / 180.0f);
        float s, c;
        flr_sincosf(x, &s, &c);
        double es = fabs((double)s - sin((double)x));
        double ec = fabs((double)c - cos((double)x));
        if (es > max_sin) max_sin = es;
        if (ec > max_cos) max_cos = ec;
    }
    for (int i = -60; i <= 60; ++i) {
        float x = (float)i * 0.1f;
        double e = fabs((double)flr_expf(x) - exp((double)x)) / (exp((double)x) + 1e-6);
        if (e > max_exp) max_exp = e;
    }
    for (int i = 1; i <= 200; ++i) {
        float x = (float)i * 0.05f;
        double e = fabs((double)flr_log2f(x) - log2((double)x));
        if (e > max_log2) max_log2 = e;
    }
    assert(max_sin < 1e-5 && max_cos < 5e-5 && max_exp < 5e-5 && max_log2 < 1e-5);

    /* NaN / Inf safety checks (P2-1: zero float->uint32 UB) */
    float qnan = NAN;
    float pinf = INFINITY;
    float ninf = -INFINITY;
    assert(flr_clampf(qnan, 0.0f, 1.0f) == 0.0f);
    assert(flr_sqrtf(qnan) == 0.0f && flr_sqrtf(-1.0f) == 0.0f);
    assert(flr_exp2f(qnan) == 0.0f && flr_exp2f(ninf) == 0.0f && flr_exp2f(pinf) > 1e30f);
    assert(flr_log2f(qnan) == -100.0f && flr_log2f(pinf) == 126.0f);
    float s_nan = 1.0f, c_nan = 0.0f;
    flr_sincosf(qnan, &s_nan, &c_nan);
    assert(s_nan == 0.0f && c_nan == 1.0f);
    flr_sincosf(pinf, &s_nan, &c_nan);
    assert(s_nan == 0.0f && c_nan == 1.0f);
    assert(flr_round_u8_dither(qnan, 0.0f) == 0u && flr_round_u8_dither(pinf, 0.0f) == 255u);
    float dummy_buf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    assert(flr_sample_uv_zero(dummy_buf, 2u, 2u, qnan, 0.5f) == 0.0f);
    assert(flr_sample_uv_zero(dummy_buf, 2u, 2u, 0.5f, qnan) == 0.0f);

    FlrTfLut lut;
    for (uint8_t cs = 0u; cs <= 2u; ++cs) {
        flr_tf_lut_build(&lut, cs);
        assert(flr_tf_encode_u8(&lut, qnan) == lut.enc_u8[0]);
        assert(flr_tf_encode_u8(&lut, pinf) == lut.enc_u8[FLR_OETF_LUT_N - 1u]);
        for (uint32_t i = 1u; i < 256u; ++i)
            assert(lut.dec_u8[i] >= lut.dec_u8[i - 1u]);
        for (uint32_t i = 1u; i < FLR_OETF_LUT_N; ++i)
            assert(lut.enc_u8[i] >= lut.enc_u8[i - 1u]);
        uint32_t lo = (cs == FLR_CS_VLOG) ? 34u : 0u;
        for (uint32_t i = lo; i < 256u; i += 17u) {
            float rt = flr_tf_encode_u8(&lut, lut.dec_u8[i]);
            assert(fabs((double)rt - (double)i) < 0.6);
        }
    }
    printf("[PASS] 1. Freestanding math (sin=%.1e, exp=%.1e, log2=%.1e), NaN/Inf guards & sRGB/V-Log/HLG LUTs OK\n",
           max_sin, max_exp, max_log2);
}

/* ---- Test 2: 256x256 2D FFT Roundtrip & Rotated Hermitian PSF Convolution ---- */
static void test_fft_and_convolution(void) {
    FlrHeapSlab *s = (FlrHeapSlab *)calloc(1u, sizeof(FlrHeapSlab));
    assert(s != NULL);
    flr_slab_init(s);

    for (uint32_t y = 0u; y < FLR_FFT_N; ++y) {
        for (uint32_t x = 0u; x < FLR_FFT_N; ++x) {
            float v = (x < 192u && y < 128u)
                    ? (0.5f * flr_sinf((float)x * 0.13f) * flr_cosf((float)y * 0.19f) + 0.5f)
                    : 0.0f;
            s->fft_re[0][y * FLR_FFT_N + x] = v;
            s->fft_im[0][y * FLR_FFT_N + x] = 0.0f;
            s->fft_re[1][y * FLR_FFT_N + x] = v;
        }
    }
    flr_fft2d_fwd_t_256(s->fft_re[0], s->fft_im[0], &s->fft_tbl);
    flr_fft2d_inv_t_256(s->fft_re[0], s->fft_im[0], &s->fft_tbl);

    double max_err = 0.0;
    for (uint32_t i = 0u; i < FLR_FFT_PIXELS; ++i) {
        double er = fabs((double)s->fft_re[0][i] - (double)s->fft_re[1][i]);
        double ei = fabs((double)s->fft_im[0][i]);
        if (er > max_err) max_err = er;
        if (ei > max_err) max_err = ei;
    }
    assert(max_err < 1e-4);

    FlrParams p = s_cfg;
    p.mode = FLR_MODE_STARBURST;
    p.angle_deg = 30;
    p.blades_idx = 1;
    p.spread = 100;
    flr_synth_psf_channel(s, 0u, 192u, 128u, &p);

    memset(s->bright[0], 0, sizeof(s->bright[0]));
    s->bright[0][64u * 192u + 185u] = 10.0f;
    flr_fft_convolve_channel(s, 0u, 192u, 128u);

    float peak_near_impulse = s->fft_re[0][64u * FLR_FFT_N + 185u];
    float max_wrap_left = 0.0f;
    for (uint32_t y = 0u; y < 128u; ++y) {
        for (uint32_t x = 0u; x < 32u; ++x) {
            float v = s->fft_re[0][y * FLR_FFT_N + x];
            if (v > max_wrap_left) max_wrap_left = v;
        }
    }
    assert(peak_near_impulse > 0.05f);
    assert(max_wrap_left < 1e-4f);
    printf("[PASS] 2. 256x256 2D FFT roundtrip err=%.2e, rotated starburst peak=%.4f, wrap=%.2e (0%% wrap-around)\n",
           max_err, peak_near_impulse, max_wrap_left);
    free(s);
}

/* ---- Test 3: Decima Scene-Adaptive AE & Sky-Washout Guard ---- */
static void test_decima_ae_and_sky_guard(void) {
    FlrHeapSlab *s = (FlrHeapSlab *)calloc(1u, sizeof(FlrHeapSlab));
    assert(s != NULL);
    flr_slab_init(s);

    const uint32_t W = 384u, H = 256u;
    uint8_t *y_dark = (uint8_t *)malloc(W * H);
    uint8_t *c_dark = (uint8_t *)malloc(W * H);
    uint8_t *y_over = (uint8_t *)malloc(W * H);
    uint8_t *c_over = (uint8_t *)malloc(W * H);
    uint8_t *y_over_nogh = (uint8_t *)malloc(W * H);
    uint8_t *c_over_nogh = (uint8_t *)malloc(W * H);
    assert(y_dark && c_dark && y_over && c_over && y_over_nogh && c_over_nogh);

    memset(y_dark, 18, W * H);
    memset(c_dark, 128, W * H);
    for (uint32_t dy = 96u; dy < 104u; ++dy)
        for (uint32_t dx = 96u; dx < 104u; ++dx)
            y_dark[dy * W + dx] = 252u;

    memset(y_over, 24, W * H);
    memset(y_over, 242, W * (H * 45u / 100u));
    memset(c_over, 128, W * H);
    memcpy(y_over_nogh, y_over, W * H);
    memcpy(c_over_nogh, c_over, W * H);

    FlrParams p = s_cfg;
    p.mode = FLR_MODE_GHOST_HALO;
    p.auto_ae = FLR_AE_STD;
    p.ghost_pct = 120;

    FlrFramePlan plan_dark, plan_over, plan_nogh;
    flr_process_frame_st(s, &plan_dark, &p, FLR_CS_SRGB, y_dark, c_dark, W, H, W, W, 1);
    flr_process_frame_st(s, &plan_over, &p, FLR_CS_SRGB, y_over, c_over, W, H, W, W, 1);
    p.ghost_pct = 0;
    flr_process_frame_st(s, &plan_nogh, &p, FLR_CS_SRGB, y_over_nogh, c_over_nogh, W, H, W, W, 1);

    assert(plan_dark.luma_avg < plan_over.luma_avg);
    assert(plan_dark.eff_thresh < plan_over.eff_thresh);

    uint32_t max_ground_y = 0u;
    int max_ghost_delta = 0;
    for (uint32_t y = H - 64u; y < H - 8u; ++y) {
        for (uint32_t x = 48u; x < W - 48u; ++x) {
            uint8_t yg = y_over[y * W + x];
            uint8_t yn = y_over_nogh[y * W + x];
            if (yg > max_ground_y) max_ground_y = yg;
            int d = abs((int)yg - (int)yn);
            if (d > max_ghost_delta) max_ghost_delta = d;
        }
    }
    assert(max_ghost_delta <= 2 && max_ground_y < 80u);
    printf("[PASS] 3. Decima AE (night T=%.3f < overcast T=%.3f) & sky-ghost guard (ghost_delta=%d, max_gnd=%u)\n",
           plan_dark.eff_thresh, plan_over.eff_thresh, max_ghost_delta, max_ground_y);
    free(y_over_nogh); free(c_over_nogh);
    free(y_dark); free(c_dark); free(y_over); free(c_over); free(s);
}

/* ---- Test 4: NV12 Even/Odd Parity (P0-3), All 6 Modes & Degenerate Bounds (P2-2) ---- */
static void test_nv12_modes_and_bounds(void) {
    FlrHeapSlab *s = (FlrHeapSlab *)calloc(1u, sizeof(FlrHeapSlab));
    assert(s != NULL);
    flr_slab_init(s);

    /* 4A: NV12 even/odd row parity on strongly tinted Anamorphic Blue streak (P0-3 regression test!) */
    const uint32_t NW = 256u, NH = 160u;
    uint8_t *ny = (uint8_t *)malloc(NW * NH);
    uint8_t *nc = (uint8_t *)malloc(NW * (NH / 2u));
    assert(ny && nc);
    memset(ny, 24, NW * NH);
    memset(nc, 128, NW * (NH / 2u));
    for (uint32_t r = 76u; r < 84u; ++r)
        for (uint32_t x = 60u; x < 68u; ++x)
            ny[r * NW + x] = 255u;

    FlrParams p_anam = s_cfg;
    p_anam.mode = FLR_MODE_ANAMORPHIC;
    p_anam.tint = FLR_TINT_BLUE;
    p_anam.intensity = 150;
    FlrFramePlan plan_nv12;
    flr_process_frame_st(s, &plan_nv12, &p_anam, FLR_CS_SRGB, ny, nc, NW, NH, NW, NW, 0);

    /* Check streak rows 80 (even) vs 81 (odd) at x=120: MUST NOT have 2-row zipper! */
    uint8_t ye = ny[80u * NW + 120u];
    uint8_t yo = ny[81u * NW + 120u];
    assert(ye > 45u && yo > 45u);
    assert(abs((int)ye - (int)yo) <= 4);
    free(ny); free(nc);

    /* 4B: All 6 modes x tints x (sRGB/V-Log/HLG) x (NV16/NV12) x odd width */
    const uint32_t W = 131u, H = 96u, S = 144u;
    uint8_t *y_buf = (uint8_t *)malloc(S * H);
    uint8_t *c_buf = (uint8_t *)malloc(S * H);
    assert(y_buf && c_buf);

    FlrFramePlan plan;
    for (int m = 0; m < FLR_MODE_COUNT; ++m) {
        memset(y_buf, 30, S * H);
        memset(c_buf, 128, S * H);
        y_buf[32u * S + 40u] = 255u;
        y_buf[32u * S + 41u] = 255u;
        FlrParams p = s_cfg;
        p.mode = m;
        p.tint = m % FLR_TINT_COUNT;
        p.blades_idx = m % 4;
        p.angle_deg = (m * 15) % 90;
        uint8_t cs = (uint8_t)(m % 3);
        int is_nv16 = (m & 1) ? 0 : 1;
        flr_process_frame_st(s, &plan, &p, cs, y_buf, c_buf, W, H, S, S, is_nv16);
        assert(y_buf[32u * S + 46u] > 30u);
    }

    /* 4C: All-black, all-white, degenerate dimensions, huge dimension overflow guard (P2-2) */
    uint32_t gw = 0u, gh = 0u;
    flr_compute_grid(0u, 0u, &gw, &gh);
    assert(gw == 192u && gh == 128u);
    flr_compute_grid(0x20000000u, 0x10000000u, &gw, &gh); /* Would overflow 32-bit without downscale! */
    assert(gw == 192u && gh == 96u);
    flr_compute_grid(10000u, 1u, &gw, &gh);
    assert(gw == 192u && gh == 32u);

    uint8_t tiny[4] = { 0, 0, 128, 128 };
    flr_extract_band(s, tiny, tiny, 1u, 1u, 1u, 1u, 1, 32u, 32u, 0u, 32u); /* src_w < 2 -> safe no-op */
    flr_extract_band(s, tiny, tiny, 4u, 0u, 4u, 4u, 1, 32u, 32u, 0u, 32u); /* slice_h == 0 -> safe no-op */
    flr_composite_rows(s, &plan, tiny, tiny, 1u, 1u, 1u, 1u, 0u, 1u, 1, 0u, 1u); /* full_w < 2 -> safe no-op */
    /* All-black & all-white full frames */
    memset(y_buf, 0, S * H); memset(c_buf, 128, S * H);
    flr_process_frame_st(s, &plan, &s_cfg, FLR_CS_SRGB, y_buf, c_buf, W, H, S, S, 1);
    assert(y_buf[32u * S + 40u] == 0u);
    memset(y_buf, 255, S * H); memset(c_buf, 128, S * H);
    flr_process_frame_st(s, &plan, &s_cfg, FLR_CS_SRGB, y_buf, c_buf, W, H, S, S, 1);
    assert(y_buf[32u * S + 40u] == 255u);

    printf("[PASS] 4. NV12 even/odd parity (ye=%u, yo=%u), 6 modes x formats, all-black/white & overflow bounds OK\n",
           ye, yo);
    free(y_buf); free(c_buf); free(s);
}

/* ---- Test 5: Real plugins/flare.c ABI v3 Lifecycle, AB-BA Lock Order, OOM & POWER_OFF ---- */
static void test_plugin_lifecycle_and_2pass(void) {
    const S5PluginDesc *desc = s5_plugin_entry();
    assert(desc != NULL && desc->magic == S5_PLUGIN_DESC_MAGIC && desc->abi_major == S5_PLUGIN_ABI_MAJOR);

    S5PluginCtx pctx = {
        .abi_major = 3u, .abi_minor = 0u, .plugin_slot = 2, .plugin_name = "flare.s5p",
        .query_service = mock_query_service,
    };

    /* 5A: Register (0 heap allocs, 1024x512 photo spec, 12 UI items) */
    g_mock_heap_allocs = g_mock_heap_frees = g_mock_toasts = 0u;
    g_mock_ui_items = 0u;
    g_mock_heap_fail = 0;
    assert(desc->on_register(&pctx) == 0);
    assert(g_mock_heap_allocs == 0u && s_slab == NULL);
    assert(g_mock_photo_reg == 1 && g_mock_photo_act == 0);
    assert(g_mock_photo_spec.min_w == 1024u && g_mock_photo_spec.min_h == 512u);
    assert(g_mock_ui_items == 12u);

    /* 5B: Boot KV replay BEFORE on_config_ready -> MUST NOT allocate yet! */
    ui_set_enabled(NULL, 1);
    assert(s_enabled == 1 && g_mock_heap_allocs == 0u && s_slab == NULL);

    /* 5C: OOM during on_config_ready -> rollback, toast fired, status shows OOM! */
    g_mock_heap_fail = 1;
    desc->on_config_ready(&pctx);
    assert(s_boot_ready == 1u && s_enabled == 0 && s_slab == NULL && g_mock_photo_act == 0);
    assert(s_oom_flag == 1u && g_mock_toasts == 1u);
    char st[64];
    ui_format_status(NULL, st, sizeof(st));
    assert(strstr(st, "内存不足") != NULL);

    /* 5D: Enable cleanly (assert_render_lock_not_held checks AB-BA order inside every photo_*!) */
    g_mock_heap_fail = 0;
    ui_set_enabled(NULL, 1);
    assert(s_enabled == 1 && s_oom_flag == 0u && s_slab != NULL && g_mock_heap_allocs == 1u && g_mock_photo_act == 1);
    assert(strstr(g_mock_exif, "Flare Anamorphic") != NULL);

    /* 5E: Pure-JPEG 2-Pass MCU-8 Non-Multiple-of-24 Simulation (phys_h 248 vs 240!) */
    const uint32_t W = 384u, H = 244u, EST_H = 88u, STRIDE = 384u; /* EST_H*3 = 264 != 244 */
    uint8_t *y_buf = (uint8_t *)malloc(STRIDE * 264u);
    uint8_t *c_buf = (uint8_t *)malloc(STRIDE * 264u);
    assert(y_buf && c_buf);
    memset(y_buf, 20, STRIDE * 264u);
    memset(c_buf, 128, STRIDE * 264u);
    for (uint32_t r = 117u; r <= 123u; ++r)
        for (uint32_t x = 117u; x <= 123u; ++x)
            y_buf[r * STRIDE + x] = 255u;

    FlrFramePlan plan;
    flr_ensure_tf(s_slab, FLR_CS_SRGB);
    plan.cs = FLR_CS_SRGB;
    flr_compute_grid(W, EST_H * 3u, &plan.gw, &plan.gh);
    flr_extract_band(s_slab, y_buf, c_buf, W, EST_H, STRIDE * 3u, STRIDE * 3u, 1, plan.gw, plan.gh, 0u, plan.gh);
    flr_meter_and_threshold(s_slab, &plan, &s_cfg);
    for (uint32_t ch = 0u; ch < 3u; ++ch) {
        flr_synth_psf_channel(s_slab, ch, plan.gw, plan.gh, &s_cfg);
        flr_fft_convolve_channel(s_slab, ch, plan.gw, plan.gh);
        flr_add_anamorphic_streak_channel(s_slab, ch, plan.gw, plan.gh, &s_cfg);
    }
    flr_prepare_ghost_source(s_slab, plan.gw, plan.gh);
    flr_render_ghosts_band(s_slab, plan.gw, plan.gh, &s_cfg, 0u, plan.gh);

    /* Pass 1 & Pass 2 both use cached phys_h = EST_H*3 -> seamless phase 0/1/2! */
    flr_composite_rows(s_slab, &plan, y_buf,               c_buf,               W, EST_H * 3u, STRIDE * 3u, STRIDE * 3u, 0u, 3u, 1, 0u, H / 3u);
    flr_composite_rows(s_slab, &plan, y_buf + STRIDE,      c_buf + STRIDE,      W, EST_H * 3u, STRIDE * 3u, STRIDE * 3u, 1u, 3u, 1, 0u, H / 3u);
    flr_composite_rows(s_slab, &plan, y_buf + STRIDE * 2u, c_buf + STRIDE * 2u, W, EST_H * 3u, STRIDE * 3u, STRIDE * 3u, 2u, 3u, 1, 0u, H / 3u);

    uint8_t y_p0 = y_buf[120u * STRIDE + 180u];
    uint8_t y_p1 = y_buf[121u * STRIDE + 180u];
    uint8_t y_p2 = y_buf[122u * STRIDE + 180u];
    assert(y_p0 > 45u && y_p1 > 45u && y_p2 > 45u);
    assert(abs((int)y_p0 - (int)y_p1) <= 8 && abs((int)y_p1 - (int)y_p2) <= 8);

    /* 5F: Seqlock param mutation, disable, UNLOAD, and non-blocking POWER_OFF! */
    uint32_t seq_before = s_cfg_seq;
    ui_set_mode(NULL, FLR_MODE_STARBURST);
    ui_set_blades(NULL, 2); /* 8 rays */
    assert((s_cfg_seq & 1u) == 0u && s_cfg_seq == seq_before + 4u);
    assert(strstr(g_mock_exif, "Flare Starburst8") != NULL);

    ui_set_enabled(NULL, 0);
    assert(s_slab == NULL && g_mock_heap_frees == 1u && g_mock_photo_act == 0 && g_mock_exif[0] == '\0');

    ui_set_enabled(NULL, 1);
    assert(s_slab != NULL && g_mock_heap_allocs == 2u);
    desc->on_deinit(&pctx, S5_DEINIT_UNLOAD);
    assert(s_slab == NULL && g_mock_heap_frees == 2u && g_mock_photo_reg == 0);

    /* Anti-resurrection check: ui_set_enabled(1) after deinit MUST be ignored! */
    ui_set_enabled(NULL, 1);
    assert(s_slab == NULL && s_enabled == 0 && g_mock_heap_allocs == 2u);

    /* Re-register & verify non-blocking POWER_OFF (ZERO photo_unregister & ZERO heap_free!) */
    g_mock_ui_items = 0u;
    assert(desc->on_register(&pctx) == 0);
    desc->on_config_ready(&pctx);
    ui_set_enabled(NULL, 1);
    FlrHeapSlab *poweroff_slab = s_slab;
    assert(poweroff_slab != NULL && g_mock_heap_allocs == 3u);
    uint32_t frees_before_poff = g_mock_heap_frees;
    desc->on_deinit(&pctx, S5_DEINIT_POWER_OFF);
    /* P0-2 verified: POWER_OFF did NOT call heap_free or photo_unregister (Core reclaims DRAM) */
    assert(s_slab == NULL && s_photo_h == S5_PHOTO_INVALID_HANDLE);
    assert(g_mock_heap_frees == frees_before_poff && g_mock_photo_reg == 1);
    /* Manually release the mock slab that Core's s5_heap_shutdown_poweroff() reclaims on HW */
    free(poweroff_slab);

    printf("[PASS] 5. ABI v3 lifecycle (AB-BA free, OOM toast, seqlock, anti-resurrection, UNLOAD & non-blocking POWER_OFF)\n");
    free(y_buf); free(c_buf);
}

int main(void) {
    test_math_and_tf();
    test_fft_and_convolution();
    test_decima_ae_and_sky_guard();
    test_nv12_modes_and_bounds();
    test_plugin_lifecycle_and_2pass();
    printf("ALL 5 FLARE HOST TESTS PASSED!\n");
    return 0;
}
