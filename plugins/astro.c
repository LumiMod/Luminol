/* Pentax-style 3-Axis (X, Y, Roll) IBIS Astrotracer: astro.s5p (strict FAT32 8.3)
 *
 * Target: Panasonic LUMIX DC-S5 / DC-S5D (MC801 V2.90, Core ABI v3 / Plugin ABI v3)
 *
 * Hardware-verified BIS coprocessor control (DC-S5D live telemetry + 03_program.bin):
 *   - Dedicated BIS coprocessor shared SRAM @ 0x7B000000 (control block 0x08A9DB90)
 *   - Per-camera factory-calibrated 3-axis inverse kinematics:
 *       0x0663A988(int32_t x_0p1um, int32_t y_0p1um, int32_t roll_mdeg)
 *     reads 0x08BEE04C (lever arms R_A1/R_A2/R_B, full-scale X/Y travel, Hall ADC mV)
 *     and writes signed 16-bit Hall targets (A1, A2, B) to [0x7B00A528 + 0x4A..0x4E].
 *   - Physical half-stroke limits (0x06306D8A..0x06306D94 & 0x08BEE04C):
 *       X = ±1272 um, Y = ±1386 um, Roll = ±0.950 deg (±950 mdeg).
 *   - Synchronous 60 Hz BIS loop hooks (3 BL call sites, zero redline conflicts):
 *       0x06715CC2 -> 0x06639B14 (bis_ring_tx funnel: catches 0xA2(2) open & 0xA2(3) close)
 *       0x0657C86A -> 0x0663A8B8 (selector guard: holds selector 1 during mode 0x11)
 *       0x065865B0 -> 0x0658647A (guaranteed 60 Hz BIS tick during long exposure)
 *   - Exact stock High-Res init sequence:
 *       zero(0,0,0) -> selector 1 -> 0xA9(0x129,0x129,0x136) -> 0xA2(0x11)
 *     waits for coprocessor confirmation *(u16*)0x08A9ED0E == 0x0011 (<= 250 ms),
 *     tracks centered (-T_eff/2 -> +T_eff/2) within safety margin, and cleanly
 *     recenters & restores normal IBIS on shutter close, timeout, or unload.
 *
 * Type-3 2-Frame Star-Centroid Self-Calibration (zero GPS / compass / focal length input):
 *   - Read-only S5PhotoPass observer (S5_PHOTO_FLAG_NO_DAG_SERIAL | S5_PHOTO_FLAG_NV12)
 *   - Extracts top 24 sub-pixel (Q12) star centroids from two untracked short frames
 *     (JPEG or RAW+JPEG), solves 2D rigid motion (dx, dy, dtheta) / dt -> (vx, vy, omega),
 *     computes max safe duration T_max, and auto-arms 3-axis tracking.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "generated/s5_redlines.h"
#include "common/s5_common.h"
#include "astro_inc/astro_math.h"

#define FOURCC_ASTR       0x52545341u /* "ASTR" */
#define COUNT_OF(a)       (sizeof(a) / sizeof((a)[0]))

/* Firmware RAM addresses (DC-S5 / DC-S5D MC801 V2.90) */
#define VA_BIS_GEOM       0x08BEE04Cu /* Per-camera factory BIS calibration geometry */
#define VA_BIS_MODE_U16   0x08A9ED0Eu /* Live BIS coprocessor mode readback */
#define VA_TICK_MS        0x08AB6394u /* RTOS 1 ms monotonic tick */
#define VA_TV_SELECTED    0x08CC57BEu /* int16_t selected shutter speed (APEX Q8, 0x4000=Bulb) */
#define VA_MODE_DIAL_U8   0x08CC1820u /* uint8_t mode dial (0x12 = M) */
#define VA_VA_MODE_U8     0x08AA0CA7u /* 1=Rec/LV, 2=Playback */
#define VA_OSD_BASE       0x0B392E90u
#define VA_OSD_SCR_ID     0x0B392E98u /* 0x1001=LiveView */

/* Firmware BL hook sites & Thumb functions */
#define CS_RING_TX        0x06715CC2u /* bl 0x06639B14 inside bis_send_cmd */
#define CS_SEL_WRITE      0x0657C86Au /* bl 0x0663A8B8 in 60 Hz BIS loop */
#define CS_BIS_TICK_60HZ  0x065865B0u /* bl 0x0658647A: 60 Hz BIS task tick */
#define CS_LVC_SEL        0x067C3D5Au /* bl 0x0681901A: LVC shot-mode (0x0801=dark, 0x0800=run) */
#define SHOT_LVC_DARK     0x0801u
#define SHOT_LVC_RUN      0x0800u

#define VA_BIS_KINEMATICS 0x0663A989u /* Thumb: void(int32_t x_0p1um, int32_t y_0p1um, int32_t roll_mdeg) */
#define VA_BIS_SET_SEL    0x0663A8B9u /* Thumb: void(uint32_t sel) */
#define VA_BIS_RING_TX    0x06639B15u /* Thumb: uint32_t(uint32_t op, uint32_t a1, uint32_t a2, uint32_t a3) */

/* 32-shot sub-pixel BIS calibration (measured on live DC-S5D P1190913..P1190955):
 *   Mode 0x06 (Full-Stroke, <0.15% center crosstalk, R^2=0.9995..0.9999, 17-18ms confirm):
 *     X: +2k/+4k/+6k/+8k/+10k/+11.5k & -4k -> up to +1139.6 um (191.9 px), dy=-0.25 px => 1.050x (Q8=269), cancel=-X
 *     Y: +2k/+4k/+6k/+8k/+10k/+12k   & -4k -> up to -1156.2 um (194.6 px), dx=-0.02 px => 1.102x (Q8=282), cancel=+Y
 *     R: +400/-400/+800/+1000        & +1.2k -> -0.890 deg zero-coupling (1.10 deg max) => 1.125x (Q8=288), cancel=+Roll
 *     Verified zero-clipping physical half-stroke in 0x06: ±1140.0 um X, ±1156.0 um Y, ±0.890 deg Roll.
 *   Mode 0x11 (High-Precision 1/4-Scale, <0.15% center crosstalk, R^2=0.9999..1.0000):
 *     X: +4k/+8k/+10k & -8k -> up to +273.6 um => 3.820x (Q8=978), cancel=-X
 *     Y: +8k/+10k     & -8k -> up to -270.9 um => 3.770x (Q8=965), cancel=+Y
 *     R: +200/+400/-400/+1000 -> -0.256 deg (rms=0.137 px) => 3.905x (Q8=1000), cancel=+Roll
 *     Verified zero-clipping physical half-stroke in 0x11: ±300.0 um X, ±318.0 um Y, ±0.256 deg Roll.
 */
#define SCALE11_X_Q8      978         /* 3.820x */
#define SCALE11_Y_Q8      965         /* 3.770x */
#define SCALE11_R_Q8      1000        /* 3.906x */
#define PHYS11_MAX_X      3000        /* ±300.0 um */
#define PHYS11_MAX_Y      3180        /* ±318.0 um */
#define PHYS11_MAX_R      256         /* ±0.256 deg */

#define SCALE06_X_Q8      269         /* 1.051x */
#define SCALE06_Y_Q8      282         /* 1.102x */
#define SCALE06_R_Q8      288         /* 1.125x */
#define PHYS06_MAX_X      11400       /* ±1140.0 um */
#define PHYS06_MAX_Y      11400       /* ±1140.0 um (95% * 282/256 = 11929 <= CMD_MAX_Y) */
#define PHYS06_MAX_R      890         /* ±0.890 deg */

#define CMD_MAX_X         11500
#define CMD_MAX_Y         12000
#define CMD_MAX_R         1000
#define CONFIRM_TIMEOUT   250u        /* ms to wait for md == target */
#define MAX_TRACK_MS      ASTRO_MAX_TRACK_MS /* Unified 30 min cap (1800 s) */
#define DEMO_HALF_X       4000        /* ±380 um in 0x06 / ±105 um in 0x11 */
#define DEMO_HALF_Y       4000        /* ±363 um in 0x06 / ±106 um in 0x11 */
#define DEMO_HALF_R       600         /* ±0.53 deg in 0x06 / ±0.15 deg in 0x11 */
#define DEMO_SPAN_MS      4000u       /* 4.0 s single-shot demo ramp */
#define DEMO_LVC_SPAN_MS  15000u      /* 15.0 s continuous multi-frame LVC demo ramp */
#define LVC_FRESH_MS      12000u      /* Covers Panasonic LVC shutter delay up to 8 s */

enum {
    MODE_OFF       = 0,
    MODE_CAL       = 1,
    MODE_TRACK     = 2,
    MODE_DEMO_X    = 3,
    MODE_DEMO_Y    = 4,
    MODE_DEMO_ROLL = 5,
};

enum {
    STROKE_PREC_11 = 0, /* Mode 0x11: ultra-low crosstalk, ±285/±313um ±0.15° */
    STROKE_FULL_06 = 1, /* Mode 0x06: 3.35x full stroke, ±955/±1050um ±0.65° */
};

enum {
    TRK_IDLE     = 0,
    TRK_WAIT_11  = 1,
    TRK_ACTIVE   = 2,
    TRK_STOPPING = 3,
};

typedef struct { uint32_t va; uint8_t n; uint16_t hw[4]; } AstroPrint;

static const AstroPrint s_prints[] = {
    { 0x06715CC2u, 4u, { 0xF723u, 0xFF27u, 0x2CA2u, 0xD002u } }, /* CS_RING_TX */
    { 0x0657C86Au, 4u, { 0xF0BEu, 0xF825u, 0x7968u, 0xB3F0u } }, /* CS_SEL_WRITE */
    { 0x065865B0u, 4u, { 0xF7FFu, 0xFF63u, 0xF000u, 0xFC89u } }, /* CS_BIS_TICK_60HZ */
    { 0x0663A988u, 4u, { 0xEE00u, 0x0A10u, 0xEEB2u, 0x1A04u } }, /* VA_BIS_KINEMATICS */
    { 0x067C3D5Eu, 2u, { 0xE000u, 0x4630u, 0x0000u, 0x0000u } }, /* post-CS_LVC_SEL (immune to lvcnd hook) */
};

static const char *const k_mode_opts[] = {
    "关闭", "2帧星点校准", "3轴星轨跟踪", "演示: X轴", "演示: Y轴", "演示: Roll轴"
};

static const uint32_t k_bulb_sec[] = { 30u, 60u, 90u, 120u, 180u, 240u, 300u, 420u, 600u, 900u };
static const char *const k_bulb_opts[] = {
    "30秒", "60秒", "90秒", "120秒", "180秒", "240秒", "300秒", "420秒", "600秒", "900秒"
};

static const uint32_t k_margin_pct[] = { 70u, 80u, 85u, 95u };
static const char *const k_margin_opts[] = {
    "70%", "80%", "85%", "95%"
};

static const char *const k_stroke_opts[] = {
    "高精度(0x11)", "大行程(0x06)"
};

/* Axis sign presets relative to DC-S5D hardware-calibrated cancellation (-X, +Y, +Roll):
 * bit0=flipX, bit1=flipY, bit2=flipRoll */
static const uint8_t k_sign_masks[] = { 0u, 1u, 2u, 3u, 4u, 7u };
static const char *const k_sign_opts[] = {
    "默认(S5已标定)", "反转X", "反转Y", "反转XY", "反转Roll", "全反转"
};

typedef uint32_t (*bis_tx_fn)(uint32_t op, uint32_t a1, uint32_t a2, uint32_t a3);
typedef void     (*bis_sel_fn)(uint32_t sel);
typedef void     (*bis_kin_fn)(int32_t x_0p1um, int32_t y_0p1um, int32_t roll_mdeg);
typedef void     (*bis_tick_fn)(void);
typedef uint32_t (*lvc_sel_fn)(uint32_t a, uint32_t b, uint32_t c, uint32_t d);

static S5CoreApi        s_api_store;
static const S5CoreApi *s_api;
static uint8_t          s_fw_ok;
static S5HookId         s_hooks[4];
static uint32_t         s_hook_n;
static bis_tx_fn        s_next_tx;
static bis_sel_fn       s_next_sel;
static bis_tick_fn      s_next_tick;
static lvc_sel_fn       s_next_lvc_sel;
static S5PhotoHandle    s_photo_h = S5_PHOTO_INVALID_HANDLE;
static S5UiHandle       s_hud_h   = S5_UI_INVALID_HANDLE;

/* LVC (Live View Composite / Live ND) state observed via CS_LVC_SEL */
static volatile uint32_t s_lvc_mode;
static volatile uint32_t s_lvc_tick;
static volatile uint8_t  s_in_lvc;
static volatile uint32_t s_lvc_subframes;

/* User settings (persisted via UI/KV) */
static int32_t  s_mode       = MODE_OFF;
static int32_t  s_stroke     = STROKE_FULL_06; /* 0x06: <0.15% crosstalk & 3.6x full stroke! */
static int32_t  s_bulb_idx   = 2; /* 90s */
static int32_t  s_margin_idx = 2; /* 85% */
static int32_t  s_sign_idx   = 0; /* default */
static int32_t  s_longexp_en = 1; /* Global >=3" long-exposure countdown (native LENR #3C3C3C UI) */

/* Global long-exposure countdown state (works even when Astrotracer is OFF; skips LVC) */
static volatile uint8_t  s_longexp_active;
static volatile uint32_t s_longexp_t0;
static volatile uint32_t s_longexp_ms; /* 0 = Bulb count-up, >=3000 = timed countdown */

/* Immutable per-exposure snapshot (prevents mid-exposure UI mutation & races) */
typedef struct {
    int32_t  mode;
    int32_t  stroke;
    uint8_t  sign_mask;
    uint8_t  in_lvc;
    uint8_t  demo;
    uint8_t  has_roll;
    uint32_t want_md;
    int32_t  lx, ly, lr;
    int32_t  vx_nm_s, vy_nm_s, omega_udeg_s;
    uint32_t span_ms;
    uint32_t hard_timeout_ms;
} AstroRunSnap;

/* Active exposure / tracking runtime state */
static volatile uint32_t s_trk_state;
static volatile uint32_t s_active_gen;
static volatile uint32_t s_bis_lock; /* P0-03: atomic lock serializing actuator writes & recenter */
static volatile uint32_t s_shot_epoch;
static AstroRunSnap      s_run;
static uint32_t s_t_open;
static uint32_t s_t_close;
static uint32_t s_t_mid_last;
static uint32_t s_t_ramp0;
static uint32_t s_trk_ticks;
static uint8_t  s_last_was_tracked; /* 0=none, 1=3-axis, 2=2-axis, 3=demo */
static AstroPose s_last_pose;

/* Type-3 2-frame calibration state (static scratch keeps stack < 250 B!) */
static uint8_t        s_cal_stage;    /* 0=need frame1, 1=have frame1 need frame2 */
static uint32_t       s_cal_epoch1;
static uint32_t       s_cal_t1_ms;
static uint32_t       s_cal_w1;
static uint32_t       s_cal_h1;
static uint32_t       s_cal_n1;
static AstroStar      s_cal_stars1[ASTRO_MAX_STARS];
static AstroStar      s_cal_cur[ASTRO_MAX_STARS];
static uint32_t       s_cal_last_seen_epoch;
static uint32_t       s_cal_last_y_phys;
static AstroCalResult s_cal;
static AstroDynOls    s_dyn_ols;
static uint32_t       s_tmax_ms;
static uint8_t        s_tmax_axis;

/* ========================= small formatting helpers ========================= */

static char *p_str(char *p, char *end, const char *s)
{
    while (*s && p < end) *p++ = *s++;
    return p;
}

static char *p_int(char *p, char *end, int32_t v)
{
    char tmp[16];
    int n = 0;
    uint32_t u;
    if (v < 0) {
        if (p < end) *p++ = '-';
        u = (uint32_t)(-(v + 1)) + 1u;
    } else {
        u = (uint32_t)v;
    }
    if (u == 0u) tmp[n++] = '0';
    else {
        while (u > 0u && n < 15) {
            tmp[n++] = (char)('0' + (u % 10u));
            u /= 10u;
        }
    }
    while (n > 0 && p < end) *p++ = tmp[--n];
    return p;
}

static void log_msg(const char *tag, int32_t a, int32_t b, int32_t c)
{
    if (!s_api || !s_api->log_str) return;
    char buf[128];
    char *p = buf, *end = buf + sizeof(buf) - 1;
    p = p_str(p, end, "[astro] ");
    p = p_str(p, end, tag);
    p = p_str(p, end, " ");
    p = p_int(p, end, a);
    p = p_str(p, end, ",");
    p = p_int(p, end, b);
    p = p_str(p, end, ",");
    p = p_int(p, end, c);
    *p = '\0';
    s_api->log_str(buf);
}

/* ========================= safety limits & helpers ========================= */

static void get_safe_limits(int32_t *lx, int32_t *ly, int32_t *lr)
{
    int32_t pct = (int32_t)k_margin_pct[(s_margin_idx >= 0 && (uint32_t)s_margin_idx < COUNT_OF(k_margin_pct))
                                        ? (uint32_t)s_margin_idx : 2u];
    int32_t px = (s_stroke == STROKE_FULL_06) ? PHYS06_MAX_X : PHYS11_MAX_X;
    int32_t py = (s_stroke == STROKE_FULL_06) ? PHYS06_MAX_Y : PHYS11_MAX_Y;
    int32_t pr = (s_stroke == STROKE_FULL_06) ? PHYS06_MAX_R : PHYS11_MAX_R;
    *lx = (px * pct) / 100;
    *ly = (py * pct) / 100;
    *lr = (pr * pct) / 100;
}

static void recompute_tmax(void)
{
    if (!s_cal.valid) { s_tmax_ms = 0u; s_tmax_axis = ASTRO_LIM_CAP; return; }
    int32_t lx, ly, lr;
    get_safe_limits(&lx, &ly, &lr);
    s_tmax_ms = astro_compute_tmax_detail(s_cal.vx_nm_s, s_cal.vy_nm_s,
                                          s_cal.has_roll ? s_cal.omega_udeg_s : 0,
                                          lx, ly, lr, &s_tmax_axis);
}

static void set_sel_raw(uint32_t sel)
{
    if (s_next_sel)
        s_next_sel(sel);
    else
        ((bis_sel_fn)(uintptr_t)VA_BIS_SET_SEL)(sel);
}

/* Convert physical sensor pose (0.1 um, mdeg) into hardware-calibrated 0x0663A988
 * command units using the immutable per-exposure snapshot s_run. */
static void apply_pose(AstroPose pose, const AstroRunSnap *run)
{
    int32_t xc, yc, rc;
    if (run->demo) {
        xc = astro_clamp32(pose.x_0p1um, -CMD_MAX_X, CMD_MAX_X);
        yc = astro_clamp32(pose.y_0p1um, -CMD_MAX_Y, CMD_MAX_Y);
        rc = astro_clamp32(pose.roll_mdeg, -CMD_MAX_R, CMD_MAX_R);
    } else {
        uint8_t mask = run->sign_mask;
        int32_t sx = (run->stroke == STROKE_FULL_06) ? SCALE06_X_Q8 : SCALE11_X_Q8;
        int32_t sy = (run->stroke == STROKE_FULL_06) ? SCALE06_Y_Q8 : SCALE11_Y_Q8;
        int32_t sr = (run->stroke == STROKE_FULL_06) ? SCALE06_R_Q8 : SCALE11_R_Q8;
        /* Default calibrated cancellation on DC-S5D: (-X, +Y, +Roll), rounded */
        int32_t x = -(int32_t)astro_sdiv64_round((int64_t)pose.x_0p1um * sx, 256ll);
        int32_t y =  (int32_t)astro_sdiv64_round((int64_t)pose.y_0p1um * sy, 256ll);
        int32_t r =  (int32_t)astro_sdiv64_round((int64_t)pose.roll_mdeg * sr, 256ll);
        if (mask & 1u) x = -x;
        if (mask & 2u) y = -y;
        if (mask & 4u) r = -r;
        xc = astro_clamp32(x, -CMD_MAX_X, CMD_MAX_X);
        yc = astro_clamp32(y, -CMD_MAX_Y, CMD_MAX_Y);
        rc = astro_clamp32(r, -CMD_MAX_R, CMD_MAX_R);
    }
    s_last_pose.x_0p1um   = xc;
    s_last_pose.y_0p1um   = yc;
    s_last_pose.roll_mdeg = rc;
    ((bis_kin_fn)(uintptr_t)VA_BIS_KINEMATICS)(xc, yc, rc);
}

static void clear_longexp(void)
{
    if (s_longexp_active) {
        s_longexp_active = 0u;
        if (s_mode == MODE_OFF && s_hud_h >= 0 && s_api && s_api->ui_set_hud_visible)
            (void)s_api->ui_set_hud_visible(s_hud_h, 0);
    }
}

/* Snap binary APEX ms (e.g. 64000/32000/16000/5036) to Panasonic nominal shutter seconds
 * so the countdown starts cleanly at 60/30/15/5 instead of 64/32/16/6. */
static uint32_t nominal_exp_ms(uint32_t ms)
{
    static const uint32_t k_nom_ms[] = {
        3200u, 4000u, 5000u, 6000u, 8000u, 10000u, 13000u,
        15000u, 20000u, 25000u, 30000u, 40000u, 50000u, 60000u
    };
    uint32_t best = ms;
    uint32_t best_diff = ms / 10u + 1u; /* within 10% tolerance */
    for (uint32_t i = 0u; i < COUNT_OF(k_nom_ms); i++) {
        uint32_t d = (ms > k_nom_ms[i]) ? (ms - k_nom_ms[i]) : (k_nom_ms[i] - ms);
        if (d < best_diff) {
            best_diff = d;
            best = k_nom_ms[i];
        }
    }
    return best;
}

static void stop_and_recenter(const char *reason)
{
    s_trk_state = TRK_STOPPING;
    s_active_gen++;
    __sync_synchronize();
    /* P0-03: Wait for any in-flight 60 Hz actuator write to finish before recentering */
    for (uint32_t spin = 0u; __sync_lock_test_and_set(&s_bis_lock, 1u) != 0u && spin < 20000u; spin++)
        __asm__ volatile("nop");
    ((bis_kin_fn)(uintptr_t)VA_BIS_KINEMATICS)(0, 0, 0);
    set_sel_raw(3u);
    s_trk_state = TRK_IDLE;
    __sync_lock_release(&s_bis_lock);
    clear_longexp(); /* P1: always clear countdown on timeout/mode-lost/abort/deinit */
    log_msg(reason, (int32_t)s_trk_ticks, s_last_pose.x_0p1um, s_last_pose.roll_mdeg);
}

static uint32_t planned_exposure_ms(void)
{
    int16_t tv = *(const volatile int16_t *)(uintptr_t)VA_TV_SELECTED;
    uint32_t ms = astro_tv_to_ms(tv);
    if (ms == 0u) {
        /* Bulb mode: use configured Bulb Target duration */
        uint32_t idx = (s_bulb_idx >= 0 && (uint32_t)s_bulb_idx < COUNT_OF(k_bulb_sec))
                     ? (uint32_t)s_bulb_idx : 2u;
        ms = k_bulb_sec[idx] * 1000u;
    }
    if (ms > MAX_TRACK_MS) ms = MAX_TRACK_MS;
    return ms;
}

/* ========================= 60 Hz BIS tracking hooks ========================= */

static int is_demo_mode(int32_t m)
{
    return (m == MODE_DEMO_X || m == MODE_DEMO_Y || m == MODE_DEMO_ROLL);
}

static AstroPose eval_demo_pose(uint32_t dt_ms, const AstroRunSnap *run)
{
    AstroPose p = { 0, 0, 0 };
    uint32_t span = (run->span_ms > 0u) ? run->span_ms : DEMO_SPAN_MS;
    if (dt_ms > span) dt_ms = span;
    if (run->mode == MODE_DEMO_X) {
        p.x_0p1um = -DEMO_HALF_X + (int32_t)astro_udiv64((uint64_t)dt_ms * (uint64_t)(2 * DEMO_HALF_X), span);
    } else if (run->mode == MODE_DEMO_Y) {
        p.y_0p1um = -DEMO_HALF_Y + (int32_t)astro_udiv64((uint64_t)dt_ms * (uint64_t)(2 * DEMO_HALF_Y), span);
    } else if (run->mode == MODE_DEMO_ROLL) {
        p.roll_mdeg = -DEMO_HALF_R + (int32_t)astro_udiv64((uint64_t)dt_ms * (uint64_t)(2 * DEMO_HALF_R), span);
    }
    return p;
}

static void step_60hz(void)
{
    /* P0-03: Non-blocking acquire — if stop_and_recenter holds s_bis_lock, skip tick cleanly */
    if (__sync_lock_test_and_set(&s_bis_lock, 1u) != 0u) return;

    uint32_t gen = s_active_gen;
    uint32_t st  = s_trk_state;
    if (st != TRK_WAIT_11 && st != TRK_ACTIVE) {
        __sync_lock_release(&s_bis_lock);
        return;
    }
    const AstroRunSnap run = s_run;
    uint32_t now = *(const volatile uint32_t *)(uintptr_t)VA_TICK_MS;

    if (st == TRK_WAIT_11) {
        uint16_t md = *(const volatile uint16_t *)(uintptr_t)VA_BIS_MODE_U16;
        if (md == (uint16_t)run.want_md) {
            if (s_trk_state != TRK_WAIT_11 || s_active_gen != gen) {
                __sync_lock_release(&s_bis_lock);
                return;
            }
            s_t_ramp0 = now;
            s_trk_ticks = 0u;
            s_last_was_tracked = run.demo ? 3u : (run.has_roll ? 1u : 2u);
            s_trk_state = TRK_ACTIVE;
            AstroPose p0 = run.demo
                ? eval_demo_pose(0u, &run)
                : astro_eval_pose(0u, run.span_ms,
                                  run.vx_nm_s, run.vy_nm_s,
                                  run.has_roll ? run.omega_udeg_s : 0,
                                  run.lx, run.ly, run.lr);
            apply_pose(p0, &run);
            set_sel_raw(1u);
            __sync_lock_release(&s_bis_lock);
            log_msg("CONFIRMED", (int32_t)run.want_md, (int32_t)(now - s_t_open), s_last_pose.x_0p1um);
            return;
        }
        if ((now - s_t_open) > CONFIRM_TIMEOUT) {
            __sync_lock_release(&s_bis_lock);
            if (s_trk_state == TRK_WAIT_11 && s_active_gen == gen) {
                stop_and_recenter("ABORT_NO_11");
                s_next_tx(0xA2u, 2u, 0u, 0u);
                s_next_tx(0x22u, 0u, 0u, 0u);
            }
            return;
        }
        ((bis_kin_fn)(uintptr_t)VA_BIS_KINEMATICS)(0, 0, 0);
        set_sel_raw(1u);
        __sync_lock_release(&s_bis_lock);
        return;
    }

    if (st == TRK_ACTIVE) {
        uint16_t md = *(const volatile uint16_t *)(uintptr_t)VA_BIS_MODE_U16;
        if (md != (uint16_t)run.want_md) {
            __sync_lock_release(&s_bis_lock);
            if (s_trk_state == TRK_ACTIVE && s_active_gen == gen)
                stop_and_recenter("MODE_LOST");
            return;
        }
        if ((now - s_t_open) >= run.hard_timeout_ms) {
            __sync_lock_release(&s_bis_lock);
            if (s_trk_state == TRK_ACTIVE && s_active_gen == gen) {
                stop_and_recenter("HARD_TIMEOUT");
                s_next_tx(0xA2u, 3u, 0u, 0u);
                s_next_tx(0x22u, 0u, 0u, 0u);
            }
            return;
        }
        uint32_t dt = now - s_t_ramp0;
        AstroPose p = run.demo
            ? eval_demo_pose(dt, &run)
            : astro_eval_pose(dt, run.span_ms,
                              run.vx_nm_s, run.vy_nm_s,
                              run.has_roll ? run.omega_udeg_s : 0,
                              run.lx, run.ly, run.lr);
        s_trk_ticks++;
        apply_pose(p, &run);
        set_sel_raw(1u);
    }
    __sync_lock_release(&s_bis_lock);
}

static void hk_bis_tick(void)
{
    s_next_tick();
    if (s_trk_state == TRK_WAIT_11 || s_trk_state == TRK_ACTIVE)
        step_60hz();
}

static void hk_sel_write(uint32_t sel)
{
    if (s_trk_state == TRK_WAIT_11 || s_trk_state == TRK_ACTIVE) {
        s_next_sel(1u);
        return;
    }
    s_next_sel(sel);
}

static uint32_t hk_lvc_sel(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    uint32_t r = s_next_lvc_sel(a, b, c, d);
    uint32_t lo = r & 0xFFFFu;
    if (lo == SHOT_LVC_DARK || lo == SHOT_LVC_RUN) {
        s_lvc_mode = lo;
        s_lvc_tick = *(const volatile uint32_t *)(uintptr_t)VA_TICK_MS;
    } else {
        s_lvc_mode = 0u;
    }
    return r;
}

static uint32_t hk_ring_tx(uint32_t op, uint32_t a1, uint32_t a2, uint32_t a3)
{
    if (op == 0xA2u) {
        if (a1 == 2u && s_trk_state == TRK_IDLE) {
            uint32_t now = *(const volatile uint32_t *)(uintptr_t)VA_TICK_MS;
            s_t_open = now;
            s_last_was_tracked = 0u;
            s_in_lvc = 0u;
            s_lvc_subframes = 0u;

            /* Detect Live View Composite (LVC / Live ND):
             *   SHOT_LVC_DARK (0x0801) = dark noise-reduction frame -> NEVER move IBIS or bump cal epoch!
             *   SHOT_LVC_RUN  (0x0800) = continuous electronic-shutter stack -> hold 0x06 across all frames! */
            int lvc_recent = (s_lvc_tick != 0u && (now - s_lvc_tick) < LVC_FRESH_MS);
            if (lvc_recent && s_lvc_mode == SHOT_LVC_DARK) {
                log_msg("LVC_DARK_SKIP", 0, 0, (int32_t)s_shot_epoch);
                return s_next_tx(op, a1, a2, a3);
            }
            s_shot_epoch++;
            int lvc_run = (lvc_recent && s_lvc_mode == SHOT_LVC_RUN);

            /* Global long-exposure countdown (>= 3" single frame or Bulb; skips LVC) */
            if (!lvc_run && s_longexp_en) {
                int16_t raw_tv = *(const volatile int16_t *)(uintptr_t)VA_TV_SELECTED;
                uint32_t raw_ms = astro_tv_to_ms(raw_tv);
                if (raw_tv == (int16_t)ASTRO_TV_BULB || raw_ms >= 3000u) {
                    s_longexp_t0     = now;
                    s_longexp_ms     = (raw_tv == (int16_t)ASTRO_TV_BULB) ? 0u : nominal_exp_ms(raw_ms);
                    s_longexp_active = 1u;
                    if (s_hud_h >= 0 && s_api && s_api->ui_set_hud_visible)
                        (void)s_api->ui_set_hud_visible(s_hud_h, 1);
                }
            }

            int should_track = 0;
            AstroRunSnap snap;
            snap.mode         = s_mode;
            snap.stroke       = s_stroke;
            snap.sign_mask    = k_sign_masks[(s_sign_idx >= 0 && (uint32_t)s_sign_idx < COUNT_OF(k_sign_masks))
                                             ? (uint32_t)s_sign_idx : 0u];
            snap.in_lvc       = (uint8_t)lvc_run;
            snap.demo         = (uint8_t)(is_demo_mode(s_mode) ? 1u : 0u);
            snap.has_roll     = s_cal.has_roll;
            snap.want_md      = (s_stroke == STROKE_FULL_06) ? 0x06u : 0x11u;
            get_safe_limits(&snap.lx, &snap.ly, &snap.lr);
            snap.vx_nm_s      = s_cal.vx_nm_s;
            snap.vy_nm_s      = s_cal.vy_nm_s;
            snap.omega_udeg_s = s_cal.omega_udeg_s;
            snap.span_ms      = 0u;
            snap.hard_timeout_ms = 0u;

            if (snap.demo) {
                should_track = 1;
                snap.span_ms = lvc_run ? DEMO_LVC_SPAN_MS : DEMO_SPAN_MS;
                snap.hard_timeout_ms = snap.span_ms + 20000u;
            } else if (s_mode == MODE_TRACK && s_cal.valid) {
                uint32_t exp_ms;
                if (lvc_run) {
                    uint32_t bidx = (s_bulb_idx >= 0 && (uint32_t)s_bulb_idx < COUNT_OF(k_bulb_sec))
                                  ? (uint32_t)s_bulb_idx : 2u;
                    exp_ms = (s_tmax_ms > 0u) ? s_tmax_ms : (k_bulb_sec[bidx] * 1000u);
                    if (exp_ms > MAX_TRACK_MS) exp_ms = MAX_TRACK_MS;
                } else {
                    exp_ms = planned_exposure_ms();
                }
                if (exp_ms >= 500u) {
                    should_track = 1;
                    snap.span_ms = (s_tmax_ms > 0u && exp_ms > s_tmax_ms) ? s_tmax_ms : exp_ms;
                    /* Exposure-safe watchdog: never recenter while planned shutter is still open! */
                    snap.hard_timeout_ms = exp_ms + 30000u;
                    if (snap.hard_timeout_ms > MAX_TRACK_MS + 30000u)
                        snap.hard_timeout_ms = MAX_TRACK_MS + 30000u;
                }
            }

            if (should_track) {
                s_run = snap;
                s_trk_ticks = 0u;
                s_in_lvc = (uint8_t)lvc_run;
                s_lvc_subframes = lvc_run ? 1u : 0u;
                s_active_gen++;
                /* Exact stock High-Res init ordering BEFORE publishing TRK_WAIT_11 */
                ((bis_kin_fn)(uintptr_t)VA_BIS_KINEMATICS)(0, 0, 0);
                set_sel_raw(1u);
                s_next_tx(0xA9u, 0x129u, 0x129u, 0x136u);
                uint32_t rc = s_next_tx(0xA2u, snap.want_md, 0u, 0u);
                __sync_synchronize();
                s_trk_state = TRK_WAIT_11;
                log_msg(lvc_run ? "ENTER_LVC" : "ENTER", (int32_t)snap.want_md, (int32_t)snap.span_ms, (int32_t)s_shot_epoch);
                return rc;
            }
        } else if (s_trk_state == TRK_WAIT_11 || s_trk_state == TRK_ACTIVE) {
            if (a1 == 2u) {
                /* Only suppress repeated 0xA2(2) during LVC electronic-shutter sub-frames */
                if (s_run.in_lvc) {
                    s_lvc_subframes++;
                    return 1u;
                }
                return 1u;
            }
            if (a1 == 3u) {
                s_t_close = *(const volatile uint32_t *)(uintptr_t)VA_TICK_MS;
                s_t_mid_last = s_t_open + ((s_t_close - s_t_open) >> 1);
                if (s_longexp_active) {
                    s_longexp_active = 0u;
                    if (s_mode == MODE_OFF && s_hud_h >= 0 && s_api && s_api->ui_set_hud_visible)
                        (void)s_api->ui_set_hud_visible(s_hud_h, 0);
                }
                stop_and_recenter(s_in_lvc ? "DONE_LVC_RESTORE" : "DONE_RESTORE");
                s_in_lvc = 0u;
            }
            return s_next_tx(op, a1, a2, a3);
        } else if (a1 == 3u && s_t_open != 0u) {
            /* Untracked exposure end (used for calibration midpoint timing!) */
            s_t_close = *(const volatile uint32_t *)(uintptr_t)VA_TICK_MS;
            s_t_mid_last = s_t_open + ((s_t_close - s_t_open) >> 1);
            if (s_longexp_active) {
                s_longexp_active = 0u;
                if (s_mode == MODE_OFF && s_hud_h >= 0 && s_api && s_api->ui_set_hud_visible)
                    (void)s_api->ui_set_hud_visible(s_hud_h, 0);
            }
        }
    }
    return s_next_tx(op, a1, a2, a3);
}

/* ========================= Type-3 2-Frame Star Calibrator ========================= */

static void astro_on_photo(void *ctx, S5PhotoPass *pass)
{
    (void)ctx;
    if (!pass || (s_mode != MODE_CAL && s_mode != MODE_TRACK))
        return;
    if (pass->is_est || pass->decimated)
        return;
    if (pass->action != S5_PHOTO_ACT_BAKE_FULL && pass->action != S5_PHOTO_ACT_BAKE_REMAINDER)
        return;
    if (!pass->y_va || pass->w < 1024u || pass->h < 512u || pass->y_stride < pass->w)
        return;

    /* Independent per-shot deduplication (one CDU pass per exposure epoch) */
    uint32_t ep = s_shot_epoch;
    if (ep != 0u && ep == s_cal_last_seen_epoch)
        return;
    if (ep == 0u && pass->y_phys == s_cal_last_y_phys)
        return;
    s_cal_last_seen_epoch = ep;
    s_cal_last_y_phys = pass->y_phys;

    /* Ensure cache coherency over exact validated span before reading Y-plane */
    if (pass->y_cached && s_api->dcache_clean_inv) {
        uint32_t bytes = (pass->h - 1u) * pass->y_stride + pass->w;
        s_api->dcache_clean_inv(pass->y_va, bytes);
        __asm__ volatile("dsb sy" ::: "memory");
    }

    uint32_t step = (pass->w >= 2400u) ? 2u : 1u;
    uint32_t n = astro_extract_stars((const uint8_t *)(uintptr_t)pass->y_va,
                                     pass->w, pass->h, pass->y_stride, step,
                                     s_cal_cur, ASTRO_MAX_STARS);
    uint32_t t_mid = (s_t_mid_last != 0u) ? s_t_mid_last
                   : *(const volatile uint32_t *)(uintptr_t)VA_TICK_MS;

    /* Causal expanding-window OLS dynamic tracking refinement in MODE_TRACK */
    if (s_mode == MODE_TRACK) {
        if (!s_cal.valid || s_cal_n1 < 2u || s_cal_w1 != pass->w || s_cal_h1 != pass->h ||
            s_dyn_ols.samples == 0u || n < 3u)
            return;
        uint32_t tau_ms = t_mid - s_cal_t1_ms;
        if (tau_ms < 1000u || tau_ms > 180000u)
            return;
        AstroCalResult meas;
        AstroMotion motion;
        int rc = astro_solve_rigid_2d(s_cal_stars1, s_cal_n1, s_cal_cur, n,
                                      pass->w, pass->h, tau_ms, &meas, &motion);
        if (rc != 0 || !meas.valid || meas.inliers < 3u || meas.residual_q4 > 24u)
            return;

        /* Compensate non-zero IBIS midpoint pose (with sign_mask consistency!) */
        if (s_last_was_tracked == 1u || s_last_was_tracked == 2u) {
            uint32_t dt_mid = (t_mid > s_t_ramp0) ? (t_mid - s_t_ramp0) : 0u;
            AstroPose pmid = astro_eval_pose(dt_mid, s_run.span_ms,
                                             s_run.vx_nm_s, s_run.vy_nm_s,
                                             s_run.has_roll ? s_run.omega_udeg_s : 0,
                                             s_run.lx, s_run.ly, s_run.lr);
            int32_t px = (s_run.sign_mask & 1u) ? -pmid.x_0p1um   : pmid.x_0p1um;
            int32_t py = (s_run.sign_mask & 2u) ? -pmid.y_0p1um   : pmid.y_0p1um;
            int32_t pr = (s_run.sign_mask & 4u) ? -pmid.roll_mdeg : pmid.roll_mdeg;
            motion.dx_nm += px * 100.0;
            motion.dy_nm += py * 100.0;
            motion.dtheta_udeg += pr * 1000.0;
        }

        /* Anti-corruption sanity gate: reject tripod bump / re-aim / cloud outlier */
        double per_sec = 1000.0 / tau_ms;
        int32_t vx_k = astro_round_i32(motion.dx_nm * per_sec);
        int32_t vy_k = astro_round_i32(motion.dy_nm * per_sec);
        int32_t om_k = astro_round_i32(motion.dtheta_udeg * per_sec);
        int32_t tol_x = astro_abs32(s_cal.vx_nm_s) / 4; if (tol_x < 600) tol_x = 600;
        int32_t tol_y = astro_abs32(s_cal.vy_nm_s) / 4; if (tol_y < 600) tol_y = 600;
        int32_t tol_r = astro_abs32(s_cal.omega_udeg_s) / 3; if (tol_r < 800) tol_r = 800;
        if (astro_abs32(vx_k - s_cal.vx_nm_s) > tol_x ||
            astro_abs32(vy_k - s_cal.vy_nm_s) > tol_y ||
            astro_abs32(om_k - s_cal.omega_udeg_s) > tol_r) {
            log_msg("DYN_SKIP", vx_k, vy_k, om_k);
            return;
        }

        int32_t nvx = s_cal.vx_nm_s, nvy = s_cal.vy_nm_s, nom = s_cal.omega_udeg_s;
        if (astro_dyn_ols_add(&s_dyn_ols, tau_ms, motion.dx_nm, motion.dy_nm,
                              motion.dtheta_udeg, &nvx, &nvy, &nom) == 0) {
            s_cal.vx_nm_s      = nvx;
            s_cal.vy_nm_s      = nvy;
            s_cal.omega_udeg_s = nom;
            s_cal.inliers      = meas.inliers;
            s_cal.residual_q4  = meas.residual_q4;
            recompute_tmax();
            log_msg("DYN_OK", s_cal.vx_nm_s, s_cal.vy_nm_s, s_cal.omega_udeg_s);
            log_msg("DYN_META", (int32_t)s_dyn_ols.samples, (int32_t)tau_ms, (int32_t)meas.inliers);

            /* Sliding re-anchor past 120s so long sessions / time-lapses never freeze at 180s */
            if (tau_ms >= 120000u && meas.inliers >= 4u && s_last_was_tracked == 0u) {
                s_cal_n1 = n;
                for (uint32_t i = 0u; i < n; i++) s_cal_stars1[i] = s_cal_cur[i];
                s_cal_t1_ms = t_mid;
                astro_dyn_ols_reset(&s_dyn_ols);
                (void)astro_dyn_ols_add(&s_dyn_ols, 30000u,
                                        s_cal.vx_nm_s * 30.0,
                                        s_cal.vy_nm_s * 30.0,
                                        s_cal.omega_udeg_s * 30.0,
                                        0, 0, 0);
            }
        }
        return;
    }

    log_msg("CAL_FRAME", (int32_t)s_cal_stage, (int32_t)n, (int32_t)t_mid);

    if (n < 2u) {
        if (s_api->ui_toast)
            s_api->ui_toast("星点不足，请对准星空重试", 2200u);
        return;
    }

    if (s_cal_stage == 0u || s_cal_w1 != pass->w || s_cal_h1 != pass->h) {
        s_cal_n1 = n;
        for (uint32_t i = 0u; i < n; i++) s_cal_stars1[i] = s_cal_cur[i];
        s_cal_t1_ms = t_mid;
        s_cal_epoch1 = ep;
        s_cal_w1 = pass->w;
        s_cal_h1 = pass->h;
        s_cal_stage = 1u;
        astro_dyn_ols_reset(&s_dyn_ols);
        if (s_api->ui_toast)
            s_api->ui_toast("校准 1/2 完成，等数秒拍第 2 张", 2400u);
        return;
    }

    /* Stage 1 -> Stage 2: solve 2D rigid star motion */
    uint32_t dt_ms = t_mid - s_cal_t1_ms;
    AstroCalResult res;
    AstroMotion motion;
    int rc = astro_solve_rigid_2d(s_cal_stars1, s_cal_n1, s_cal_cur, n,
                                  pass->w, pass->h, dt_ms, &res, &motion);
    s_cal_stage = 0u;
    if (rc == 0 && res.valid && s_mode == MODE_CAL) {
        s_cal = res;
        astro_dyn_ols_reset(&s_dyn_ols);
        (void)astro_dyn_ols_add(&s_dyn_ols, dt_ms, motion.dx_nm, motion.dy_nm,
                                motion.dtheta_udeg, 0, 0, 0);
        recompute_tmax();
        s_mode = MODE_TRACK; /* Auto-arm 3-axis tracking! */
        if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
        if (s_api->ui_invalidate)     s_api->ui_invalidate();
        log_msg("CAL_OK", s_cal.vx_nm_s, s_cal.vy_nm_s, s_cal.omega_udeg_s);
        if (s_api->ui_toast)
            s_api->ui_toast("3轴校准完成，已自动就绪", 2600u);
    } else {
        log_msg("CAL_FAIL", rc, (int32_t)dt_ms, (int32_t)n);
        if (s_api->ui_toast)
            s_api->ui_toast("星点匹配失败，请稳定机位重拍", 2400u);
    }
}

static void astro_on_exif(void *ctx, char *out_note, uint32_t cap)
{
    (void)ctx;
    if (!out_note || cap < 16u) return;
    if (s_last_was_tracked == 1u) {
        char *p = p_str(out_note, out_note + cap - 1u, "Astro 3-Axis");
        *p = '\0';
    } else if (s_last_was_tracked == 2u) {
        char *p = p_str(out_note, out_note + cap - 1u, "Astro 2-Axis");
        *p = '\0';
    } else if (s_last_was_tracked == 3u) {
        char *p = p_str(out_note, out_note + cap - 1u, "Astro Demo");
        *p = '\0';
    }
}

/* ========================= UI Callbacks ========================= */

static int32_t get_mode(void *ctx) { (void)ctx; return s_mode; }
static void set_mode(void *ctx, int32_t v)
{
    (void)ctx;
    if (v < MODE_OFF || v > MODE_DEMO_ROLL) v = MODE_OFF;
    if (s_trk_state != TRK_IDLE) {
        if (s_api->ui_toast) s_api->ui_toast("曝光结束后再切换", 1800u);
        return;
    }
    if (v == MODE_TRACK && !s_cal.valid) {
        if (s_api->ui_toast) s_api->ui_toast("请先完成「2帧星点校准」", 2000u);
        return;
    }
    s_mode = v;
    if (v == MODE_CAL) {
        s_cal_stage = 0u;
        s_cal.valid = 0u;
        recompute_tmax();
    }
    if (s_photo_h >= 0 && s_api->photo_set_active)
        s_api->photo_set_active(s_photo_h, (v != MODE_OFF) ? 1 : 0);
    if (s_hud_h >= 0 && s_api->ui_set_hud_visible)
        (void)s_api->ui_set_hud_visible(s_hud_h, (v != MODE_OFF) ? 1 : 0);
}

static int32_t get_stroke(void *ctx) { (void)ctx; return s_stroke; }
static void set_stroke(void *ctx, int32_t v)
{
    (void)ctx;
    if (s_trk_state != TRK_IDLE) return;
    s_stroke = (v == STROKE_FULL_06) ? STROKE_FULL_06 : STROKE_PREC_11;
    recompute_tmax();
}

static int32_t get_bulb(void *ctx) { (void)ctx; return s_bulb_idx; }
static void set_bulb(void *ctx, int32_t v)
{
    (void)ctx;
    if (v < 0 || (uint32_t)v >= COUNT_OF(k_bulb_sec)) v = 2;
    s_bulb_idx = v;
}

static int32_t get_margin(void *ctx) { (void)ctx; return s_margin_idx; }
static void set_margin(void *ctx, int32_t v)
{
    (void)ctx;
    if (v < 0 || (uint32_t)v >= COUNT_OF(k_margin_pct)) v = 2;
    s_margin_idx = v;
    recompute_tmax();
}

static int32_t get_sign(void *ctx) { (void)ctx; return s_sign_idx; }
static void set_sign(void *ctx, int32_t v)
{
    (void)ctx;
    if (v < 0 || (uint32_t)v >= COUNT_OF(k_sign_masks)) v = 0;
    s_sign_idx = v;
}

static int32_t get_longexp(void *ctx) { (void)ctx; return s_longexp_en ? 1 : 0; }
static void set_longexp(void *ctx, int32_t v)
{
    (void)ctx;
    s_longexp_en = v ? 1 : 0;
    if (!s_longexp_en && s_longexp_active) {
        s_longexp_active = 0u;
        if (s_mode == MODE_OFF && s_hud_h >= 0 && s_api && s_api->ui_set_hud_visible)
            (void)s_api->ui_set_hud_visible(s_hud_h, 0);
    }
}

/* Format signed 0.1-unit value as "+3.6" or "-1.8" */
static char *p_dec1(char *p, char *end, int32_t v_0p1)
{
    if (v_0p1 >= 0 && p < end) *p++ = '+';
    if (v_0p1 < 0) {
        if (p < end) *p++ = '-';
        v_0p1 = -v_0p1;
    }
    p = p_int(p, end, v_0p1 / 10);
    if (p < end) *p++ = '.';
    p = p_int(p, end, v_0p1 % 10);
    return p;
}

static void fmt_status(void *ctx, char *dst, uint32_t cap)
{
    (void)ctx;
    if (!dst || cap == 0u) return;
    char *p = dst, *end = dst + cap - 1u;
    if (!s_fw_ok) {
        p = p_str(p, end, "未启用(固件不匹配)");
    } else if (s_trk_state == TRK_ACTIVE) {
        uint32_t elap_s = (*(const volatile uint32_t *)(uintptr_t)VA_TICK_MS - s_t_ramp0) / 1000u;
        p = p_str(p, end, s_in_lvc ? "LVC跟踪 " : "跟踪中 ");
        p = p_int(p, end, (int32_t)elap_s);
        p = p_str(p, end, "s");
        if (s_in_lvc && s_lvc_subframes > 0u) {
            p = p_str(p, end, " x");
            p = p_int(p, end, (int32_t)s_lvc_subframes);
        }
    } else if (s_mode == MODE_CAL) {
        p = p_str(p, end, (s_cal_stage == 0u) ? "校准中: 请拍第 1 张" : "校准中: 请拍第 2 张");
    } else if (s_cal.valid) {
        p = p_str(p, end, "已校准 ");
        p = p_int(p, end, (int32_t)s_cal.inliers);
        p = p_str(p, end, "星 残差");
        p = p_int(p, end, (int32_t)((s_cal.residual_q4 * 10u) / 16u) / 10);
        if (p < end) *p++ = '.';
        p = p_int(p, end, (int32_t)((s_cal.residual_q4 * 10u) / 16u) % 10);
        p = p_str(p, end, "px");
    } else if (is_demo_mode(s_mode)) {
        p = p_str(p, end, (s_mode == MODE_DEMO_X) ? "演示就绪(X轴)"
                        : (s_mode == MODE_DEMO_Y) ? "演示就绪(Y轴)"
                                                  : "演示就绪(Roll轴)");
    } else {
        p = p_str(p, end, "待机 (未校准)");
    }
    *p = '\0';
}

/* Live T_max & bottleneck readout (before calibration: 24/50mm reference estimate!) */
static void fmt_tmax(void *ctx, char *dst, uint32_t cap)
{
    (void)ctx;
    if (!dst || cap == 0u) return;
    char *p = dst, *end = dst + cap - 1u;
    if (s_cal.valid) {
        static const char *const k_lim[4] = { "上限", "X受限", "Y受限", "Roll受限" };
        p = p_int(p, end, (int32_t)(s_tmax_ms / 1000u));
        p = p_str(p, end, "秒 (");
        p = p_str(p, end, k_lim[s_tmax_axis & 3u]);
        p = p_str(p, end, ")");
    } else {
        /* Reference equatorial max exposure (celestial equator: v = f * 7.292e-5 rad/s):
         *   24mm: 1750 nm/s, 50mm: 3646 nm/s, 135mm: 9844 nm/s */
        int32_t lx, ly, lr;
        get_safe_limits(&lx, &ly, &lr);
        if (s_stroke == STROKE_FULL_06) {
            uint32_t t50  = astro_compute_tmax_ms(3646, 0, 0, lx, ly, lr) / 1000u;
            uint32_t t135 = astro_compute_tmax_ms(9844, 0, 0, lx, ly, lr) / 1000u;
            p = p_str(p, end, "50mm:");
            p = p_int(p, end, (int32_t)t50);
            p = p_str(p, end, "s 135mm:");
            p = p_int(p, end, (int32_t)t135);
            p = p_str(p, end, "s");
        } else {
            uint32_t t24 = astro_compute_tmax_ms(1750, 0, 0, lx, ly, lr) / 1000u;
            uint32_t t50 = astro_compute_tmax_ms(3646, 0, 0, lx, ly, lr) / 1000u;
            p = p_str(p, end, "24mm:");
            p = p_int(p, end, (int32_t)t24);
            p = p_str(p, end, "s 50mm:");
            p = p_int(p, end, (int32_t)t50);
            p = p_str(p, end, "s");
        }
    }
    *p = '\0';
}

/* Live calibrated drift rate OR active physical travel budget */
static void fmt_budget(void *ctx, char *dst, uint32_t cap)
{
    (void)ctx;
    if (!dst || cap == 0u) return;
    char *p = dst, *end = dst + cap - 1u;
    if (s_cal.valid) {
        p = p_str(p, end, "X");
        p = p_dec1(p, end, (int32_t)astro_sdiv64_round(s_cal.vx_nm_s, 100ll));
        p = p_str(p, end, " Y");
        p = p_dec1(p, end, (int32_t)astro_sdiv64_round(s_cal.vy_nm_s, 100ll));
        p = p_str(p, end, " R");
        p = p_dec1(p, end, (int32_t)astro_sdiv64_round(s_cal.omega_udeg_s, 100ll));
    } else {
        int32_t lx, ly, lr;
        get_safe_limits(&lx, &ly, &lr);
        p = p_str(p, end, "±");
        p = p_int(p, end, lx / 10);
        p = p_str(p, end, "/");
        p = p_int(p, end, ly / 10);
        p = p_str(p, end, "μm ±0.");
        int32_t r_cdeg = lr / 10; /* 0.01 deg */
        if (r_cdeg < 10 && p < end) *p++ = '0';
        p = p_int(p, end, r_cdeg);
        p = p_str(p, end, "°");
    }
    *p = '\0';
}

/* ========================= Live View Step-by-Step Guidance HUD ========================= */

static inline uint8_t as_rd8(uint32_t va) { return *(const volatile uint8_t *)(uintptr_t)va; }
static inline uint16_t as_rd16(uint32_t va) { return *(const volatile uint16_t *)(uintptr_t)va; }

static int astro_is_clean_lv(void)
{
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) return 0;
    if (as_rd8(VA_VA_MODE_U8) == 2u) return 0;
    if (as_rd16(VA_OSD_SCR_ID) != 0x1001u) return 0;
    if (as_rd8(VA_OSD_BASE + 0u) != 0u || as_rd8(VA_OSD_BASE + 1u) != 0u ||
        as_rd8(VA_OSD_BASE + 2u) != 0u) return 0;
    if (as_rd16(VA_OSD_BASE + 4u) != 0u) return 0;
    if (as_rd8(VA_OSD_BASE + 0x43u) != 0u || as_rd8(VA_OSD_BASE + 0x44u) != 0u) return 0;
    return 1;
}

static void astro_draw_outlined(int32_t x, int32_t y, uint32_t col, const char *s)
{
    s_api->gfx_draw_text(x + 1, y + 1, 1u, S5_UI_COL_DARK, s);
    s_api->gfx_draw_text(x, y, 1u, col, s);
}

/* The rail is the safe travel of the limiting axis, not a second shutter
 * countdown. The bright segment is the planned sweep, the cursor is the
 * last commanded position (not Hall feedback). No work in the BIS task. */
static void draw_travel(int32_t x, int32_t y, int32_t w, uint32_t now, int night)
{
    if (!s_api->gfx_fill_rrect || w < 80) return;
    uint32_t gen = s_active_gen;
    int active = s_trk_state == TRK_ACTIVE;
    int32_t pos = 0;
    uint32_t span = 0u, stroke = 0u;
    uint8_t axis = ASTRO_LIM_CAP;
    int ready = s_mode == MODE_TRACK && s_cal.valid;
    if (active) {
        const AstroRunSnap r = s_run;
        uint32_t dt = now - s_t_ramp0;
        if ((int32_t)dt < 0) dt = 0u;
        span = r.span_ms;
        int full = r.stroke == STROKE_FULL_06;
        if (r.demo) {
            axis = (uint8_t)(r.mode - MODE_DEMO_X + ASTRO_LIM_X);
            stroke = span;
        } else {
            stroke = astro_stroke_duration(r.vx_nm_s, r.vy_nm_s,
                    r.has_roll ? r.omega_udeg_s : 0, r.lx, r.ly, r.lr, &axis);
        }
        if (axis == ASTRO_LIM_X)
            pos = astro_travel_position(s_last_pose.x_0p1um, r.demo ? DEMO_HALF_X : r.lx,
                                        r.demo ? 256 : (full ? SCALE06_X_Q8 : SCALE11_X_Q8));
        if (axis == ASTRO_LIM_Y)
            pos = astro_travel_position(s_last_pose.y_0p1um, r.demo ? DEMO_HALF_Y : r.ly,
                                        r.demo ? 256 : (full ? SCALE06_Y_Q8 : SCALE11_Y_Q8));
        if (axis == ASTRO_LIM_ROLL)
            pos = astro_travel_position(s_last_pose.roll_mdeg, r.demo ? DEMO_HALF_R : r.lr,
                                        r.demo ? 256 : (full ? SCALE06_R_Q8 : SCALE11_R_Q8));
        if (gen != s_active_gen || s_trk_state != TRK_ACTIVE) return;
        uint32_t left = astro_travel_left_ms(stroke, span, dt);
        static const char *const names[] = { "", "X", "Y", "Roll" };
        char text[72], *p = text, *end = text + sizeof(text) - 1;
        p = p_str(p, end, r.demo ? "DEMO " : "IBIS ");
        p = p_str(p, end, names[axis & 3u]);
        p = p_str(p, end, pos >= 10 ? " +" : " ");
        p = p_int(p, end, pos / 10);
        p = p_str(p, end, "%  ");
        if (dt >= span) {
            p = p_str(p, end, "行程结束");
        } else {
            p = p_str(p, end, r.demo ? "剩余 " : "距限 ");
            p = p_int(p, end, (int32_t)((left + 999u) / 1000u));
            p = p_str(p, end, "s");
        }
        *p = '\0';
        if (night) {
            int32_t tw = s_api->gfx_measure_text ? s_api->gfx_measure_text(1u, text) : w;
            s_api->gfx_draw_text(x + (w - tw) / 2, y, 1u, S5_UI_COL_MUTED, text);
        } else {
            astro_draw_outlined(x, y, S5_UI_COL_WHITE, text);
        }
        y += 39;
    } else if (ready) {
        int32_t lx, ly, lr;
        get_safe_limits(&lx, &ly, &lr);
        stroke = astro_stroke_duration(s_cal.vx_nm_s, s_cal.vy_nm_s,
                    s_cal.has_roll ? s_cal.omega_udeg_s : 0, lx, ly, lr, &axis);
        span = planned_exposure_ms();
        if (span < 500u) span = 0u;
        if (span > s_tmax_ms) span = s_tmax_ms;
    }
    int32_t half = (w - 8) / 2, mid = x + w / 2;
    int32_t sweep = stroke ? (int32_t)((uint32_t)half * span / stroke) : 0;
    int32_t cursor = mid + half * pos / 1000;
    uint32_t tick = night ? 0x3C3C3CFFu : 0xDDDDDDFFu;
    uint32_t marker = night ? 0x606060FFu : 0xFFB414FFu;
    s_api->gfx_fill_rrect(x, y + 4, w, 8, 0, 0x000000CCu);
    s_api->gfx_fill_rrect(mid - half, y + 6, 2 * half, 4, 0, night ? 0x232323FFu : 0x727272FFu);
    if (sweep > 0)
        s_api->gfx_fill_rrect(mid - sweep, y + 5, 2 * sweep, 6, 0, tick);
    for (int32_t i = -1; i <= 1; i++)
        s_api->gfx_fill_rrect(mid + i * half - 1, y + 2, 2, 12, 0, tick);
    if (active || ready) {
        s_api->gfx_fill_rrect(cursor - 4, y, 8, 16, 0, 0x000000FFu);
        s_api->gfx_fill_rrect(cursor - 2, y, 4, 16, 0, marker);
    }
}

static void astro_hud_render(void *ctx, int32_t vp_w, int32_t vp_h)
{
    (void)ctx;
    if (!s_fw_ok || !s_api || !s_api->gfx_draw_text)
        return;
    if (vp_w < 320 || vp_h < 240)
        return;

    uint32_t now = *(const volatile uint32_t *)(uintptr_t)VA_TICK_MS;

    /* Global Long-Exposure Countdown: exact stock Panasonic LENR #000000 + #3C3C3C dim-gray style,
     * prompt text omitted, giant centered remaining-seconds digit only. */
    if (s_longexp_active && s_longexp_en) {
        uint32_t elap_ms = now - s_longexp_t0;
        uint32_t lim_ms  = (s_longexp_ms > 0u) ? (s_longexp_ms + 15000u) : (MAX_TRACK_MS + 15000u);
        if (elap_ms > lim_ms || (s_api->ui_is_open && s_api->ui_is_open())) {
            s_longexp_active = 0u;
            if (s_mode == MODE_OFF && s_hud_h >= 0 && s_api->ui_set_hud_visible)
                (void)s_api->ui_set_hud_visible(s_hud_h, 0);
            return;
        }
        uint32_t disp_s;
        if (s_longexp_ms > 0u) {
            disp_s = (s_longexp_ms > elap_ms) ? ((s_longexp_ms - elap_ms + 999u) / 1000u) : 1u;
        } else {
            disp_s = elap_ms / 1000u; /* Bulb count-up */
        }
        char nbuf[16];
        char *np = p_int(nbuf, nbuf + sizeof(nbuf) - 1u, (int32_t)disp_s);
        *np = '\0';

        if (s_api->gfx_fill_rrect) {
            /* Full-screen opaque pure-black night backdrop + #3C3C3C thin 2px stock LENR frame */
            s_api->gfx_fill_rrect(0, 0, vp_w, vp_h, 0, 0x000000FFu);
            int32_t bw = 360, bh = 180;
            int32_t bx = (vp_w - bw) / 2;
            int32_t by = (vp_h - bh) / 2;
            s_api->gfx_fill_rrect(bx, by, bw, 2, 0, 0x3C3C3CFFu);
            s_api->gfx_fill_rrect(bx, by + bh - 2, bw, 2, 0, 0x3C3C3CFFu);
            s_api->gfx_fill_rrect(bx, by, 2, bh, 0, 0x3C3C3CFFu);
            s_api->gfx_fill_rrect(bx + bw - 2, by, 2, bh, 0, 0x3C3C3CFFu);
            int32_t tw = s_api->gfx_measure_text ? s_api->gfx_measure_text(0u, nbuf) : 48;
            int32_t tx = bx + (bw - tw) / 2;
            int32_t ty = by + (bh - 36) / 2;
            s_api->gfx_draw_text(tx, ty, 0u, S5_UI_COL_MUTED, nbuf);
            if (s_trk_state == TRK_ACTIVE && vp_h >= 360 && vp_w >= bw)
                draw_travel(bx, by + bh + 12, bw, now, 1);
        }
        return;
    }

    if (s_mode == MODE_OFF || !astro_is_clean_lv())
        return;

    char line[96];
    char *p = line, *end = line + sizeof(line) - 1u;
    uint32_t tx_col = S5_UI_COL_WHITE;

    if (s_trk_state == TRK_ACTIVE) {
        uint32_t elap = (now - s_t_ramp0) / 1000u;
        uint32_t tot  = s_run.span_ms / 1000u;
        tx_col = S5_UI_COL_AMBER; /* Panasonic active yellow accent */
        p = p_str(p, end, s_in_lvc ? "ASTRO LVC  " : "ASTRO  ");
        p = p_int(p, end, (int32_t)elap);
        p = p_str(p, end, "/");
        p = p_int(p, end, (int32_t)tot);
        p = p_str(p, end, "s");
        if (s_in_lvc && s_lvc_subframes > 0u) {
            p = p_str(p, end, " x");
            p = p_int(p, end, (int32_t)s_lvc_subframes);
        }
    } else if (s_mode == MODE_CAL) {
        if (s_cal_stage == 0u) {
            p = p_str(p, end, "ASTRO  校准 1/2 · 对准星空拍第 1 张");
        } else {
            uint32_t dt_s = (now - s_cal_t1_ms) / 1000u;
            if (dt_s < 5u) {
                p = p_str(p, end, "ASTRO  校准 2/2 · 勿动机位 等5s (");
                p = p_int(p, end, (int32_t)dt_s);
                p = p_str(p, end, "s)");
            } else {
                tx_col = S5_UI_COL_AMBER;
                p = p_str(p, end, "ASTRO  校准 2/2 · 可拍第 2 张 (");
                p = p_int(p, end, (int32_t)dt_s);
                p = p_str(p, end, "s)");
            }
        }
    } else if (s_mode == MODE_TRACK && s_cal.valid) {
        static const char *const k_lim[4] = { "上限", "X", "Y", "Roll" };
        p = p_str(p, end, "ASTRO  就绪 · 最长");
        p = p_int(p, end, (int32_t)(s_tmax_ms / 1000u));
        p = p_str(p, end, "s (");
        p = p_str(p, end, k_lim[s_tmax_axis & 3u]);
        p = p_str(p, end, ")");
    } else if (is_demo_mode(s_mode)) {
        p = p_str(p, end, (s_mode == MODE_DEMO_X) ? "ASTRO  演示: X轴"
                        : (s_mode == MODE_DEMO_Y) ? "ASTRO  演示: Y轴"
                                                  : "ASTRO  演示: Roll轴");
    } else {
        return;
    }
    *p = '\0';

    /* Aligned directly with Panasonic's top-left OSD text column (under LUT Film S-Curve) */
    astro_draw_outlined(160, 88, tx_col, line);
    if (vp_w >= 520)
        draw_travel(160, 125, 360, now, 0);
}

/* ========================= Lifecycle & Fingerprints ========================= */

static int fw_verify(void)
{
    for (uint32_t i = 0u; i < COUNT_OF(s_prints); i++) {
        const AstroPrint *p = &s_prints[i];
        if (s5_addr_is_protected(p->va, (uint32_t)p->n * 2u))
            return 0;
        const volatile uint16_t *m = (const volatile uint16_t *)(uintptr_t)p->va;
        for (uint32_t k = 0u; k < p->n; k++) {
            if (m[k] != p->hw[k]) return 0;
        }
    }
    return 1;
}

static void read_camera_limits(void)
{
    /* Limits are selected dynamically by s_stroke in get_safe_limits(). */
    recompute_tmax();
}

static void astro_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason)
{
    (void)ctx;
    if (s_trk_state == TRK_WAIT_11 || s_trk_state == TRK_ACTIVE) {
        stop_and_recenter("DEINIT_RESTORE");
        if (reason == S5_DEINIT_UNLOAD) {
            ((bis_tx_fn)(uintptr_t)VA_BIS_RING_TX)(0xA2u, 3u, 0u, 0u);
            ((bis_tx_fn)(uintptr_t)VA_BIS_RING_TX)(0x22u, 0u, 0u, 0u);
        }
    }
    clear_longexp();
    if (s_hud_h >= 0 && s_api && s_api->ui_set_hud_visible) {
        (void)s_api->ui_set_hud_visible(s_hud_h, 0);
        s_hud_h = S5_UI_INVALID_HANDLE;
    }
    if (s_photo_h >= 0 && s_api && s_api->photo_unregister) {
        s_api->photo_unregister(s_photo_h);
        s_photo_h = S5_PHOTO_INVALID_HANDLE;
    }
    if (reason == S5_DEINIT_UNLOAD && s_api && s_api->hook_remove) {
        for (uint32_t i = 0u; i < s_hook_n; i++)
            s_api->hook_remove(s_hooks[i]);
    }
    s_hook_n = 0u;
}

static int astro_on_register(const S5PluginCtx *ctx)
{
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR ||
        s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    if (!api->hook_bl || !api->hook_remove)
        return -1;

    s_api = api;
    s_hook_n = 0u;
    s_trk_state = TRK_IDLE;
    s_shot_epoch = 0u;
    s_cal_stage = 0u;
    s_cal.valid = 0u;
    s_tmax_ms = 0u;
    s_last_was_tracked = 0u;
    s_longexp_active = 0u;
    s_longexp_t0 = 0u;
    s_longexp_ms = 0u;
    s_photo_h = S5_PHOTO_INVALID_HANDLE;
    s_hud_h   = S5_UI_INVALID_HANDLE;

    s_fw_ok = fw_verify() ? 1u : 0u;

    if (s_fw_ok) {
        read_camera_limits();
        S5HookId id0 = 0u, id1 = 0u, id2 = 0u, id3 = 0u;
        if (api->hook_bl(CS_RING_TX, (void *)hk_ring_tx, &id0, (void **)&s_next_tx) != S5_HOOK_OK) {
            astro_deinit(ctx, S5_DEINIT_UNLOAD); s_fw_ok = 0u;
        } else {
            s_hooks[s_hook_n++] = id0;
            if (api->hook_bl(CS_SEL_WRITE, (void *)hk_sel_write, &id1, (void **)&s_next_sel) != S5_HOOK_OK) {
                astro_deinit(ctx, S5_DEINIT_UNLOAD); s_fw_ok = 0u;
            } else {
                s_hooks[s_hook_n++] = id1;
                if (api->hook_bl(CS_BIS_TICK_60HZ, (void *)hk_bis_tick, &id2, (void **)&s_next_tick) != S5_HOOK_OK) {
                    astro_deinit(ctx, S5_DEINIT_UNLOAD); s_fw_ok = 0u;
                } else {
                    s_hooks[s_hook_n++] = id2;
                    if (api->hook_bl(CS_LVC_SEL, (void *)hk_lvc_sel, &id3, (void **)&s_next_lvc_sel) != S5_HOOK_OK) {
                        astro_deinit(ctx, S5_DEINIT_UNLOAD); s_fw_ok = 0u;
                    } else {
                        s_hooks[s_hook_n++] = id3;
                    }
                }
            }
        }
    }

    if (s_fw_ok && api->photo_register) {
        S5PhotoEffectSpec pspec;
        pspec.plugin_fourcc = FOURCC_ASTR;
        pspec.flags         = S5_PHOTO_FLAG_NO_DAG_SERIAL | S5_PHOTO_FLAG_NV12;
        pspec.min_w         = 1024u;
        pspec.min_h         = 512u;
        pspec.ctx           = 0;
        pspec.process       = astro_on_photo;
        pspec.on_exif       = astro_on_exif;
        s_photo_h = api->photo_register(&pspec);
        if (s_photo_h >= 0 && api->photo_set_active)
            api->photo_set_active(s_photo_h, 0);
    }

    if (s_fw_ok && api->ui_register_hud) {
        static const S5UiHudSpec hud_spec = {
            .plugin_fourcc = FOURCC_ASTR,
            .name          = "Astrotracer Guidance HUD",
            .refresh_ms    = 1000u, /* 1 Hz countdown/timer when active, 0 Hz when OFF */
            .ctx           = 0,
            .on_render     = astro_hud_render,
            .on_key        = 0,
        };
        s_hud_h = api->ui_register_hud(&hud_spec);
        if (s_hud_h >= 0 && api->ui_set_hud_visible)
            (void)api->ui_set_hud_visible(s_hud_h, 0);
    }

    S5UiHandle l1 = api->ui_add_l1_tab("赤道仪", FOURCC_ASTR);
    if (l1 < 0) {
        astro_deinit(ctx, S5_DEINIT_UNLOAD);
        return -10;
    }

    static const S5UiItemSpec items[] = {
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "运行模式",
            .ctx = 0, .get_val = get_mode, .set_val = set_mode,
            .enum_labels = k_mode_opts, .enum_count = (uint8_t)COUNT_OF(k_mode_opts),
        },
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 6u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "行程模式",
            .ctx = 0, .get_val = get_stroke, .set_val = set_stroke,
            .enum_labels = k_stroke_opts, .enum_count = (uint8_t)COUNT_OF(k_stroke_opts),
        },
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "B门预设时长",
            .ctx = 0, .get_val = get_bulb, .set_val = set_bulb,
            .enum_labels = k_bulb_opts, .enum_count = (uint8_t)COUNT_OF(k_bulb_opts),
        },
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 3u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "行程安全余量",
            .ctx = 0, .get_val = get_margin, .set_val = set_margin,
            .enum_labels = k_margin_opts, .enum_count = (uint8_t)COUNT_OF(k_margin_opts),
        },
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 4u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "轴向极性",
            .ctx = 0, .get_val = get_sign, .set_val = set_sign,
            .enum_labels = k_sign_opts, .enum_count = (uint8_t)COUNT_OF(k_sign_opts),
        },
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 9u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "长曝光倒计时",
            .ctx = 0, .get_val = get_longexp, .set_val = set_longexp,
        },
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "状态",
            .format_val = fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 7u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "最长曝光",
            .format_val = fmt_tmax,
        },
        {
            .plugin_fourcc = FOURCC_ASTR, .item_id = 8u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "行程/速率",
            .format_val = fmt_budget,
        },
    };
    for (uint32_t i = 0u; i < COUNT_OF(items); i++) {
        if (api->ui_register_item(l1, &items[i]) < 0) {
            astro_deinit(ctx, S5_DEINIT_UNLOAD);
            return -11;
        }
    }

    api->trace_push('A');
    api->log_str(s_fw_ok ? "[astro] 3-axis IBIS Astrotracer ready\n"
                         : "[astro] fingerprint mismatch: inactive\n");
    return 0;
}

static const S5PluginDesc g_astro_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "astro",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = astro_on_register,
    .on_config_ready = 0,
    .on_deinit       = astro_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void)
{
    return &g_astro_desc;
}
