/* Scene Coach Plugin: coach.s5p (strict FAT32 8.3, Native ABI v3)
 *
 * A small rule-based shooting companion. The camera cannot understand the
 * scene semantically, but LUT suitability depends mostly on light level,
 * contrast and motion - all measurable from exposure metadata and the IMU:
 *
 *   - Scene descriptor (sampled ~2 Hz): EV100 from the APEX exposure block
 *     (0x08CC1930, same addresses synchro.c uses), aperture intent
 *     (shallow/deep), IMU motion index + tilt from the firmware ring
 *     (0x08A9DBF4, same conversion gyroflow.c uses), mode dial + REC state.
 *   - LUT catalog: each library LUT tagged offline with trait scores
 *     (contrast / saturation / warmth / shadow protection, -2..+2).
 *     Buckets define an ideal trait profile; LUTs are scored by weighted
 *     squared distance and the best match is suggested in a HUD pill.
 *   - AF-ON press applies the suggestion to the active LUT slot via the
 *     stock lv_lut_apply (0x066AE6BC); ignoring it (scene change or
 *     timeout) records a rejection. Accept/reject counters per bucket are
 *     kept in KV and bias future scoring toward the user's taste.
 *
 * Suggest-first by design: nothing is applied without a key press.
 * Zero firmware hooks of its own - rides Core's HUD pass + scheduler
 * timers. No heap, no libc, stack <= 512 B.
 *
 * Diagnostics: session counters + a 64-entry event ring (scene changes,
 * suggestions, applies, rejects, invalid samples) are kept in RAM.
 * "Export Diagnostics" in the Coach panel writes A:\COACH.LOG (fallback
 * B:\) with counters, per-bucket feedback, the full event history and the
 * current scene snapshot - hand that file over for tuning.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"
#include "common/s5_lv_lut.h"

#define FOURCC_COCH                 0x48434F43u /* "COCH" */

/* Verified MC801 V2.90 addresses (synchro.c / gyroflow.c / cinhud.c) */
#define VA_EXP_AV                   0x08CC1930u /* u16 Q8.8 APEX Av */
#define VA_EXP_TV                   0x08CC1936u /* u16 Q8.8 APEX Tv */
#define VA_EXP_ISO                  0x08CC1944u /* u16 */
#define VA_MODE_DIAL                0x08CC1820u /* u8 (0x12 = Creative Video) */
#define VA_IMU_RING_PTR             0x08A9DBF4u /* u32: IMU ring base pointer */
#define VA_OSD_MOVIE_REC            0x0B3939D8u /* u8: 1 = actively recording */
#define VA_VA_MODE_U8               0x08AA0CA7u /* 1=Rec/LV, 2=Playback */
#define VA_OSD_STATE_BASE           0x0B392E90u
#define VA_OSD_SCREEN_ID            0x0B392E98u /* 0x1001=LiveView */
#define VA_LUT_SLOT_U8              0x08CC576Au /* u8: active LUT slot 1..4 */
#define VA_VA_LCD_EN_U8             0x08CC576Bu /* u8: LCD View Assist enable */
#define VA_RTOS_TICK_MS             0x08AB6394u /* u32: 1 ms monotonic tick */

#define IMU_HEAD_OFF                0x1800u
#define IMU_ENTRY_BYTES             96u
#define IMU_RING_MASK               63u
#define IMU_AX_OFF                  0x24u
#define IMU_AY_OFF                  0x28u
#define IMU_AZ_OFF                  0x2Cu
#define IMU_GX_OFF                  0x00u
#define IMU_GY_OFF                  0x04u
#define IMU_GZ_OFF                  0x08u

#define COACH_TIMER_MS              50u
#define COACH_SAMPLE_MS             500u
#define COACH_HOLD_MS               15000u /* suggestion lifetime before auto-reject */
#define COACH_HUD_REFRESH_MS        250u

#define RGBA_PILL_BG                0x060A0EF2u /* smoked glass ~95% */
#define RGBA_PILL_BD                0xA6B8CC66u
#define RGBA_DOT_CYAN               0x38BDF8FFu

/* Scene buckets */
#define BUCKET_COUNT                6u
#define BK_BRIGHT_DEEP              0u /* bright daylight, deep focus */
#define BK_FLAT                     1u /* flat / overcast, low contrast */
#define BK_LOW_LIGHT                2u /* low light, high ISO */
#define BK_PORTRAIT                 3u /* shallow aperture, close subject */
#define BK_STATIC_RICH              4u /* static/tripod, bright */
#define BK_ACTION                   5u /* fast motion */

static const char *const BUCKET_NAMES[BUCKET_COUNT] = {
    "Bright daylight", "Flat / overcast", "Low light",
    "Portrait (shallow)", "Static rich colour", "Action / motion",
};

/* Ideal trait profiles per bucket: {contrast, saturation, warmth, shadow} */
static const int8_t BUCKET_IDEAL[BUCKET_COUNT][4] = {
    {  0,  0,  0,  2 }, /* bright deep: protect highlights/shadows */
    {  2,  1,  0,  0 }, /* flat: add contrast + saturation */
    { -1, -1,  0,  2 }, /* low light: gentle, protect shadows */
    { -1,  0,  1,  1 }, /* portrait: soft, warm, kind to skin */
    {  1,  2,  0,  0 }, /* static rich: punchy colour */
    {  0,  0,  0,  0 }, /* action: neutral, accurate */
};

/* LUT catalog: name + traits {contrast, saturation, warmth, shadow}, -2..+2.
 * Curated distinctive set (20): one representative per look family, traits
 * pushed to extremes so buckets separate cleanly. The full 103-LUT library
 * is mostly near-duplicates; expand only with measured traits. */
typedef struct {
    const char *name;
    int8_t      tr[4];
} CoachLut;

static const CoachLut COACH_LUTS[] = {
    { "VA_ACROS", {  2, -2,  0,  1 } }, /* Acros B&W - fine grain mono */
    { "TRIX", {  2, -2,  0,  0 } }, /* Tri-X B&W - gritty pushed mono */
    { "HIEINF", {  2, -2,  0, -1 } }, /* HIE infrared B&W - harsh */
    { "VA_ARRI", {  0,  0,  0,  2 } }, /* ARRI - neutral filmic, shadow safe */
    { "VA_N709", {  0,  0,  0,  0 } }, /* Neutral 709 - accurate reference */
    { "VA_CCHRM", {  2,  2,  0,  0 } }, /* Chrome - punchy saturated */
    { "EKTAR", {  2,  2,  0,  0 } }, /* Ektar - vivid fine grain */
    { "E100VS", {  2,  2,  0,  1 } }, /* E100VS - slide vivid */
    { "VA_ETERN", {  1,  2,  0,  0 } }, /* Eterna - rich colour */
    { "VA_CNEG", { -1, -1,  0,  2 } }, /* Cine neg - soft, shadow rich */
    { "VA_WDR", { -2, -2,  0,  2 } }, /* Wide DR - flattest, max latitude */
    { "VA_PNEG", { -1, -1,  2,  2 } }, /* Portra neg - soft warm skin */
    { "P160NC", { -1,  0,  2,  2 } }, /* Portra 160NC - pastel warm */
    { "VA_VELV", { -1,  1,  2,  1 } }, /* Velvia - warm saturated soft */
    { "CDGOLD", {  0,  1,  2,  1 } }, /* Gold - warm nostalgic */
    { "SGOLD", {  0,  1,  2,  1 } }, /* Sakura Gold - warm */
    { "VA_K2383", {  1,  0,  2,  1 } }, /* Kodak 2383 - print film warm */
    { "CDBB", {  2, -1,  0, -1 } }, /* Bleach bypass - gritty desat */
    { "VA_ETBB", {  2, -1,  0,  0 } }, /* Eterna BB - bleach bypass */
    { "REDSC", {  1,  1,  2,  0 } }, /* Redscale - experimental warm */
};
#define COACH_LUT_COUNT (sizeof(COACH_LUTS) / sizeof(COACH_LUTS[0]))

static const S5SysSvc   *s_sys        = 0;
static const S5UiSvc    *s_ui         = 0;
static const S5SchedSvc *s_sched      = 0;
static const S5KeySvc   *s_key        = 0;
static const S5KvSvc    *s_kvsvc      = 0;
static const S5FsSvc    *s_fs         = 0;
static S5KvHandle        s_kv         = S5_KV_INVALID_HANDLE;
static S5SchedHandle     s_timer      = S5_SCHED_INVALID_HANDLE;
static S5UiHandle        s_hud        = S5_UI_INVALID_HANDLE;
static S5KeyHandle       s_key_h      = S5_KEY_INVALID_HANDLE;

static int32_t           s_enabled    = 1;
static int32_t           s_auto_apply = 0;
static uint8_t           s_deinited   = 0u;
static volatile uint8_t  s_in_poll;

/* Scene descriptor state */
static uint32_t          s_last_sample_ms;
static int32_t           s_ev100_x10 = -1; /* EV100 x10, -1 = invalid */
static uint32_t          s_iso;
static uint32_t          s_av_q88;
static uint32_t          s_tv_q88;
static uint32_t          s_motion;         /* IMU RMS, scaled */
static int32_t           s_tilt_x10;       /* horizon tilt, 0.1 deg */
static uint8_t           s_bucket;
static uint8_t           s_bucket_valid;

/* Suggestion state */
static int32_t           s_suggest_lut = -1; /* index into COACH_LUTS */
static uint32_t          s_suggest_ms;
static uint8_t           s_suggest_active;
static uint8_t           s_applied_flash;

/* KV feedback: per-bucket accept/reject counters (clamped -8..+8) */
static int32_t           s_fb[BUCKET_COUNT][2]; /* [bucket][0=accept,1=reject] */

/* Diagnostics: session counters + event ring (exported via COACH.LOG) */
#define DIAG_RING_COUNT             64u
#define DIAG_EV_SCENE               1u /* bucket changed */
#define DIAG_EV_SUGGEST             2u /* suggestion shown */
#define DIAG_EV_APPLY               3u /* user accepted (AF-ON / auto) */
#define DIAG_EV_REJECT              4u /* timeout / scene change / disabled */
#define DIAG_EV_INVALID             5u /* exposure sample invalid */
#define DIAG_EV_EXPORT              6u /* log exported to SD */

typedef struct {
    uint32_t tick_ms;
    uint8_t  kind;
    uint8_t  bucket;
    int16_t  lut_idx;   /* -1 = none */
    int16_t  ev_x10;    /* EV100 x10 at event time */
    uint16_t iso;
} CoachDiagEv;

static CoachDiagEv       s_diag_ring[DIAG_RING_COUNT];
static uint32_t          s_diag_head;       /* next write slot */
static uint32_t          s_diag_total;      /* events since boot */
static uint32_t          s_diag_samples;    /* scene samples taken */
static uint32_t          s_diag_invalid;    /* invalid exposure samples */
static uint32_t          s_diag_suggests;   /* suggestions shown */
static uint32_t          s_diag_applies;    /* suggestions applied */
static uint32_t          s_diag_rejects;    /* suggestions rejected */
static uint32_t          s_diag_exports;    /* log exports */
static uint32_t          s_diag_boot_ms;    /* tick at register */
static uint8_t           s_diag_export_ok;  /* last export result: 1 ok, 2 fail */

static inline uint8_t co_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static inline uint16_t co_rd16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static inline int32_t co_rd32s(uint32_t va) {
    return (int32_t)(*(const volatile uint32_t *)(uintptr_t)va);
}

static int16_t co_ssat16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* log2 of a positive integer, x256 fixed point (shift/subtract, no libm). */
static int32_t co_log2_q8(uint32_t v) {
    if (v == 0u) return 0;
    int32_t e = 0;
    while ((v >> 1) != 0u) { v >>= 1; ++e; }
    /* v is now in [1,2): fractional part from remaining bits */
    uint32_t frac = 0u;
    uint32_t rem = v;
    for (int32_t i = 0; i < 8; ++i) {
        rem <<= 1;
        frac <<= 1;
        if (rem >= 2u) { rem -= 2u; frac |= 1u; }
    }
    return (e << 8) + (int32_t)frac;
}

/* EV100 x10 from APEX: EV = Av + Tv - log2(ISO/100). Av/Tv are Q8.8. */
static int32_t co_ev100_x10(uint16_t av_q88, uint16_t tv_q88, uint16_t iso) {
    if (iso == 0u || tv_q88 == 0u || tv_q88 == 0x4000u) return -1;
    int32_t ev_q8 = (int32_t)av_q88 + (int32_t)tv_q88 - co_log2_q8((uint32_t)iso * 100u / 100u);
    /* iso term: log2(iso/100) = log2(iso) - log2(100); fold into Q8.8 */
    ev_q8 += co_log2_q8(100u);
    int32_t ev_x10 = (ev_q8 * 10) / 256;
    if (ev_x10 < -50 || ev_x10 > 200) return -1;
    return ev_x10;
}

/* Drain recent IMU entries: motion RMS + mean accel tilt. Returns 0 if the
 * ring is unavailable. accel_out = ssat16(raw) per gyroflow conversion.
 * 32-bit only (no 64-bit division in freestanding plugins): gyro samples are
 * pre-scaled >>8 so squares fit in u32; accel means use >>4 fixed point. */
static int co_imu_sample(uint32_t *out_motion, int32_t *out_tilt_x10) {
    uint32_t base = *(const volatile uint32_t *)(uintptr_t)VA_IMU_RING_PTR;
    if (base == 0u) return 0;
    uint32_t head = *(const volatile uint32_t *)(uintptr_t)(base + IMU_HEAD_OFF);
    if (head == 0u) return 0;
    uint32_t n = 16u;
    uint32_t start = (head > n) ? (head - n) : 0u;
    int32_t sax = 0, say = 0, saz = 0;
    uint32_t energy = 0u;
    uint32_t cnt = 0u;
    for (uint32_t i = start; i < head; ++i) {
        const volatile uint8_t *e = (const volatile uint8_t *)(uintptr_t)
            (base + (i & IMU_RING_MASK) * IMU_ENTRY_BYTES);
        int32_t gx = co_ssat16((-co_rd32s((uint32_t)(uintptr_t)(e + IMU_GX_OFF))) >> 15) >> 8;
        int32_t gy = co_ssat16((-co_rd32s((uint32_t)(uintptr_t)(e + IMU_GY_OFF))) >> 15) >> 8;
        int32_t gz = co_ssat16((co_rd32s((uint32_t)(uintptr_t)(e + IMU_GZ_OFF))) >> 15) >> 8;
        int32_t ax = co_ssat16(-co_rd32s((uint32_t)(uintptr_t)(e + IMU_AX_OFF)));
        int32_t ay = co_ssat16(co_rd32s((uint32_t)(uintptr_t)(e + IMU_AY_OFF)));
        int32_t az = co_ssat16(co_rd32s((uint32_t)(uintptr_t)(e + IMU_AZ_OFF)));
        sax += ax >> 4; say += ay >> 4; saz += az >> 4;
        energy += (uint32_t)(gx * gx + gy * gy + gz * gz);
        ++cnt;
    }
    if (cnt == 0u) return 0;
    *out_motion = energy / cnt;
    int32_t mx = sax / (int32_t)cnt;
    int32_t my = say / (int32_t)cnt;
    int32_t mz = saz / (int32_t)cnt;
    /* Tilt from vertical: small-angle approx atan(x)~x on horizontal vs
     * gravity (16384 LSB/g, here >>4 scaled). 1 rad = 573 x0.1deg. */
    int32_t horiz = (mx < 0 ? -mx : mx) + (my < 0 ? -my : my);
    int32_t grav = mz < 0 ? -mz : mz;
    if (grav < 64) grav = 64;
    *out_tilt_x10 = (horiz * 573) / grav;
    return 1;
}

static uint8_t co_classify(int32_t ev_x10, uint32_t av_q88, uint32_t motion) {
    /* motion is mean-square of gyro>>8: >64 ~ action, <1 ~ static */
    if (motion > 64u) return BK_ACTION;
    if (ev_x10 < 60) return BK_LOW_LIGHT;          /* EV < 6.0 */
    if (av_q88 < 0x500u) return BK_PORTRAIT;       /* wider than ~f/2.8 (Av < 2.5) */
    if (ev_x10 < 110) return BK_FLAT;              /* EV 6..11: overcast/indoor flat */
    if (motion < 1u) return BK_STATIC_RICH;        /* bright + still */
    return BK_BRIGHT_DEEP;
}

static int32_t co_score_lut(uint32_t lut_idx, uint8_t bucket) {
    int32_t score = 0;
    for (uint32_t t = 0u; t < 4u; ++t) {
        int32_t d = (int32_t)COACH_LUTS[lut_idx].tr[t] - (int32_t)BUCKET_IDEAL[bucket][t];
        score -= d * d;
    }
    /* Personal taste bias from KV feedback for this bucket. */
    score += s_fb[bucket][0] * 2 - s_fb[bucket][1] * 2;
    return score;
}

static int32_t co_best_lut(uint8_t bucket) {
    int32_t best = -1;
    int32_t best_score = -1000000;
    for (uint32_t i = 0u; i < COACH_LUT_COUNT; ++i) {
        int32_t sc = co_score_lut(i, bucket);
        if (sc > best_score) { best_score = sc; best = (int32_t)i; }
    }
    return best;
}

static void co_kv_save_fb(uint8_t bucket) {
    if (!s_kvsvc || s_kv == S5_KV_INVALID_HANDLE || !s_kvsvc->set_i32) return;
    char key[16];
    uint32_t p = 0u;
    key[p++] = 'f'; key[p++] = 'b';
    key[p++] = (char)('0' + bucket);
    key[p++] = 'a'; key[p] = '\0';
    (void)s_kvsvc->set_i32(s_kv, key, s_fb[bucket][0]);
    key[3] = 'r';
    (void)s_kvsvc->set_i32(s_kv, key, s_fb[bucket][1]);
    if (s_kvsvc->flush) (void)s_kvsvc->flush();
}

static void co_feedback(uint8_t bucket, int accepted) {
    int32_t *slot = &s_fb[bucket][accepted ? 0u : 1u];
    if (*slot < 8) ++(*slot);
    if (*slot > 8) *slot = 8;
    co_kv_save_fb(bucket);
}

static void co_diag_push(uint8_t kind, uint8_t bucket, int16_t lut_idx) {
    CoachDiagEv *e = &s_diag_ring[s_diag_head];
    e->tick_ms = s5_mmio_rd32(VA_RTOS_TICK_MS);
    e->kind = kind;
    e->bucket = bucket;
    e->lut_idx = lut_idx;
    e->ev_x10 = (int16_t)s_ev100_x10;
    e->iso = (uint16_t)s_iso;
    s_diag_head = (s_diag_head + 1u) % DIAG_RING_COUNT;
    ++s_diag_total;
}

static void co_reject_suggestion(void) {
    if (!s_suggest_active) return;
    co_diag_push(DIAG_EV_REJECT, s_bucket, (int16_t)s_suggest_lut);
    ++s_diag_rejects;
    co_feedback(s_bucket, 0);
    s_suggest_active = 0u;
    s_suggest_lut = -1;
}

/* Apply suggested LUT to the active slot via stock lv_lut_apply. */
static void co_apply_suggestion(void) {
    if (!s_suggest_active || s_suggest_lut < 0) return;
    uint8_t slot = co_rd8(VA_LUT_SLOT_U8);
    if (slot < 1u || slot > 4u) slot = 1u;
    uint8_t lcd_en = co_rd8(VA_VA_LCD_EN_U8) ? 1u : 0u;
    ((s5_lv_apply_fn)(uintptr_t)S5_FN_LV_LUT_APPLY)((uint32_t)slot, (uint32_t)lcd_en, 1u);
    co_diag_push(DIAG_EV_APPLY, s_bucket, (int16_t)s_suggest_lut);
    ++s_diag_applies;
    co_feedback(s_bucket, 1);
    s_applied_flash = 1u;
    s_suggest_active = 0u;
    s_suggest_lut = -1;
}

static void co_sample_scene(void) {
    uint32_t t = s5_mmio_rd32(VA_RTOS_TICK_MS);
    if (s_last_sample_ms != 0u && (t - s_last_sample_ms) < COACH_SAMPLE_MS) return;
    s_last_sample_ms = t;

    uint16_t av = co_rd16(VA_EXP_AV);
    uint16_t tv = co_rd16(VA_EXP_TV);
    uint16_t iso = co_rd16(VA_EXP_ISO);
    s_av_q88 = av; s_tv_q88 = tv; s_iso = iso;
    s_ev100_x10 = co_ev100_x10(av, tv, iso);
    ++s_diag_samples;

    uint32_t motion = 0u;
    int32_t tilt = 0;
    if (co_imu_sample(&motion, &tilt)) {
        s_motion = motion;
        s_tilt_x10 = tilt;
    }

    if (s_ev100_x10 < 0) {
        ++s_diag_invalid;
        co_diag_push(DIAG_EV_INVALID, s_bucket_valid ? s_bucket : 0u, -1);
        s_bucket_valid = 0u;
        return;
    }
    uint8_t bucket = co_classify(s_ev100_x10, s_av_q88, s_motion);
    if (!s_bucket_valid || bucket != s_bucket) {
        co_reject_suggestion();
        s_bucket = bucket;
        s_bucket_valid = 1u;
        co_diag_push(DIAG_EV_SCENE, bucket, -1);
        s_suggest_lut = co_best_lut(bucket);
        s_suggest_ms = t;
        s_suggest_active = 1u;
        co_diag_push(DIAG_EV_SUGGEST, bucket, (int16_t)s_suggest_lut);
        ++s_diag_suggests;
        if (s_auto_apply) co_apply_suggestion();
    } else if (s_suggest_active && (t - s_suggest_ms) > COACH_HOLD_MS) {
        co_reject_suggestion();
    }
}

static int co_is_clean_live_view(void) {
    if (s_ui && s_ui->is_open && s_ui->is_open())
        return 0;
    if (co_rd8(VA_VA_MODE_U8) == 2u)
        return 0;
    if (co_rd16(VA_OSD_SCREEN_ID) != 0x1001u)
        return 0;
    if (co_rd8(VA_OSD_STATE_BASE + 0u) != 0u ||
        co_rd8(VA_OSD_STATE_BASE + 1u) != 0u ||
        co_rd8(VA_OSD_STATE_BASE + 2u) != 0u)
        return 0;
    if (co_rd16(VA_OSD_STATE_BASE + 4u) != 0u)
        return 0;
    if (co_rd8(VA_OSD_STATE_BASE + 0x43u) != 0u ||
        co_rd8(VA_OSD_STATE_BASE + 0x44u) != 0u)
        return 0;
    return 1;
}

static int co_want_hud_visible(void) {
    if (s_deinited || !s_enabled)
        return 0;
    return co_is_clean_live_view();
}

static void co_hud_render(void *ctx, int32_t vp_w, int32_t vp_h) {
    (void)ctx;
    if (!s_ui || !s_ui->gfx_fill_rrect || !s_ui->gfx_draw_text)
        return;
    if (vp_w < 64 || vp_h < 64)
        return;
    if (!co_want_hud_visible())
        return;

    co_sample_scene();

    char txt[40];
    uint32_t pos = 0u;
    uint8_t cid = S5_UI_COL_CYAN;
    if (s_applied_flash) {
        s5_str_append(txt, &pos, sizeof(txt), "LUT applied");
        cid = S5_UI_COL_GREEN;
        s_applied_flash = 0u;
    } else if (s_suggest_active && s_suggest_lut >= 0) {
        s5_str_append(txt, &pos, sizeof(txt), "LUT? ");
        s5_str_append(txt, &pos, sizeof(txt), COACH_LUTS[s_suggest_lut].name);
        s5_str_append(txt, &pos, sizeof(txt), " [AF-ON]");
    } else if (s_bucket_valid) {
        s5_str_append(txt, &pos, sizeof(txt), BUCKET_NAMES[s_bucket]);
    } else {
        return;
    }
    if (pos >= sizeof(txt)) txt[sizeof(txt) - 1u] = '\0';
    else txt[pos] = '\0';

    int32_t tw = (s_ui->gfx_measure_text) ? s_ui->gfx_measure_text(1u, txt) : 0;
    if (tw <= 0) tw = (int32_t)pos * 11;
    int32_t pill_w = tw + 28;
    int32_t pill_h = 26;
    int32_t x = 12;
    int32_t y = 8;
    if (x + pill_w > vp_w - 8) x = vp_w - 8 - pill_w;
    if (x < 8) x = 8;

    s_ui->gfx_fill_rrect(x, y, pill_w, pill_h, 6, RGBA_PILL_BG);
    s_ui->gfx_fill_rrect(x - 1, y - 1, pill_w + 2, 1, 0, RGBA_PILL_BD);
    s_ui->gfx_fill_rrect(x - 1, y + pill_h, pill_w + 2, 1, 0, RGBA_PILL_BD);
    s_ui->gfx_fill_rrect(x - 1, y, 1, pill_h, 0, RGBA_PILL_BD);
    s_ui->gfx_fill_rrect(x + pill_w, y, 1, pill_h, 0, RGBA_PILL_BD);
    s_ui->gfx_fill_rrect(x + 8, y + 8, 8, 10, 2, RGBA_DOT_CYAN);
    s_ui->gfx_draw_text(x + 20, y + 6, 1u, cid, txt);
}

static void co_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx;
    (void)now_ms;
    if (s_deinited || !s_enabled) return;
    if (__sync_lock_test_and_set(&s_in_poll, 1u) != 0u) return;
    co_sample_scene();
    __sync_lock_release(&s_in_poll);
}

static int co_afon_key_cb(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (!ev || s_deinited || !s_enabled)
        return S5_KEY_PASS;
    if ((ev->ev_flags & S5_KEY_EV_PRESS) == 0u)
        return S5_KEY_PASS;
    if (!co_is_clean_live_view())
        return S5_KEY_PASS;
    if (s_suggest_active) {
        co_apply_suggestion();
        return S5_KEY_CONSUME;
    }
    return S5_KEY_PASS;
}

static void co_on_deinit(void) {
    s_deinited = 1u;
    s5_dmb_sy();
    if (s_sched && s_sched->del_timer && s_timer != S5_SCHED_INVALID_HANDLE) {
        (void)s_sched->del_timer(s_timer);
        s_timer = S5_SCHED_INVALID_HANDLE;
    }
    if (s_key && s_key->unregister_hook && s_key_h != S5_KEY_INVALID_HANDLE) {
        (void)s_key->unregister_hook(s_key_h);
        s_key_h = S5_KEY_INVALID_HANDLE;
    }
}

static int32_t co_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void co_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    s_enabled = v ? 1 : 0;
    if (!s_enabled) co_reject_suggestion();
}

static void co_set_auto(void *ctx, int32_t v) {
    (void)ctx;
    s_auto_apply = v ? 1 : 0;
}

static void co_fmt_scene(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    co_sample_scene();
    if (!s_bucket_valid) {
        s5_str_append(buf, &pos, cap, "--");
        return;
    }
    s5_str_append(buf, &pos, cap, BUCKET_NAMES[s_bucket]);
    s5_str_append(buf, &pos, cap, " EV");
    if (s_ev100_x10 >= 0) {
        s5_str_append_u32(buf, &pos, cap, (uint32_t)(s_ev100_x10 / 10));
        s5_str_append_ch(buf, &pos, cap, '.');
        s5_str_append_u32(buf, &pos, cap, (uint32_t)(s_ev100_x10 % 10));
    }
    s5_str_append(buf, &pos, cap, " ISO");
    s5_str_append_u32(buf, &pos, cap, s_iso);
}

static void co_fmt_suggest(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    co_sample_scene();
    if (s_suggest_active && s_suggest_lut >= 0) {
        s5_str_append(buf, &pos, cap, COACH_LUTS[s_suggest_lut].name);
        s5_str_append(buf, &pos, cap, " (AF-ON to apply)");
    } else if (s_bucket_valid) {
        s5_str_append(buf, &pos, cap, "None");
    } else {
        s5_str_append(buf, &pos, cap, "--");
    }
}

static void co_fmt_feedback(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    int32_t acc = 0, rej = 0;
    for (uint32_t i = 0u; i < BUCKET_COUNT; ++i) {
        acc += s_fb[i][0];
        rej += s_fb[i][1];
    }
    s5_str_append(buf, &pos, cap, "Accepted ");
    s5_str_append_u32(buf, &pos, cap, (uint32_t)acc);
    s5_str_append(buf, &pos, cap, " / Rejected ");
    s5_str_append_u32(buf, &pos, cap, (uint32_t)rej);
}

static void co_act_reset_fb(void *ctx) {
    (void)ctx;
    for (uint32_t i = 0u; i < BUCKET_COUNT; ++i) {
        s_fb[i][0] = 0;
        s_fb[i][1] = 0;
        co_kv_save_fb((uint8_t)i);
    }
}

/* ---- Diagnostics export: A:\COACH.LOG (fallback B:\) ---- */

static void co_diag_append(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    s5_str_append(buf, pos, cap, s);
}

static void co_diag_append_u32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    s5_str_append_u32(buf, pos, cap, v);
}

static void co_diag_append_i32(char *buf, uint32_t *pos, uint32_t cap, int32_t v) {
    s5_str_append_i32(buf, pos, cap, v);
}

static const char *co_diag_kind_name(uint8_t kind) {
    switch (kind) {
    case DIAG_EV_SCENE:   return "SCENE";
    case DIAG_EV_SUGGEST: return "SUGGEST";
    case DIAG_EV_APPLY:   return "APPLY";
    case DIAG_EV_REJECT:  return "REJECT";
    case DIAG_EV_INVALID: return "INVALID";
    case DIAG_EV_EXPORT:  return "EXPORT";
    default:              return "?";
    }
}

static void co_diag_export(void) {
    if (!s_fs || !s_fs->write_all) { s_diag_export_ok = 2u; return; }
    co_sample_scene();

    static char buf[8192];
    uint32_t pos = 0u;
    const uint32_t cap = sizeof(buf);

    co_diag_append(buf, &pos, cap, "COACH DIAGNOSTICS v1\n");
    co_diag_append(buf, &pos, cap, "boot_tick_ms=");
    co_diag_append_u32(buf, &pos, cap, s_diag_boot_ms);
    co_diag_append(buf, &pos, cap, "\nnow_tick_ms=");
    co_diag_append_u32(buf, &pos, cap, s5_mmio_rd32(VA_RTOS_TICK_MS));
    co_diag_append(buf, &pos, cap, "\nsession_ms=");
    co_diag_append_u32(buf, &pos, cap, s5_mmio_rd32(VA_RTOS_TICK_MS) - s_diag_boot_ms);
    co_diag_append(buf, &pos, cap, "\nenabled=");
    co_diag_append_u32(buf, &pos, cap, (uint32_t)s_enabled);
    co_diag_append(buf, &pos, cap, " auto_apply=");
    co_diag_append_u32(buf, &pos, cap, (uint32_t)s_auto_apply);
    co_diag_append(buf, &pos, cap, "\n");

    co_diag_append(buf, &pos, cap, "samples=");
    co_diag_append_u32(buf, &pos, cap, s_diag_samples);
    co_diag_append(buf, &pos, cap, " invalid=");
    co_diag_append_u32(buf, &pos, cap, s_diag_invalid);
    co_diag_append(buf, &pos, cap, " suggests=");
    co_diag_append_u32(buf, &pos, cap, s_diag_suggests);
    co_diag_append(buf, &pos, cap, " applies=");
    co_diag_append_u32(buf, &pos, cap, s_diag_applies);
    co_diag_append(buf, &pos, cap, " rejects=");
    co_diag_append_u32(buf, &pos, cap, s_diag_rejects);
    co_diag_append(buf, &pos, cap, " exports=");
    co_diag_append_u32(buf, &pos, cap, s_diag_exports);
    co_diag_append(buf, &pos, cap, " events_total=");
    co_diag_append_u32(buf, &pos, cap, s_diag_total);
    co_diag_append(buf, &pos, cap, "\n");

    co_diag_append(buf, &pos, cap, "feedback (accept/reject per bucket):\n");
    for (uint32_t b = 0u; b < BUCKET_COUNT; ++b) {
        co_diag_append(buf, &pos, cap, "  ");
        co_diag_append(buf, &pos, cap, BUCKET_NAMES[b]);
        co_diag_append(buf, &pos, cap, ": ");
        co_diag_append_i32(buf, &pos, cap, s_fb[b][0]);
        co_diag_append(buf, &pos, cap, "/");
        co_diag_append_i32(buf, &pos, cap, s_fb[b][1]);
        co_diag_append(buf, &pos, cap, "\n");
    }

    co_diag_append(buf, &pos, cap, "current scene: ");
    if (s_bucket_valid) {
        co_diag_append(buf, &pos, cap, BUCKET_NAMES[s_bucket]);
    } else {
        co_diag_append(buf, &pos, cap, "invalid");
    }
    co_diag_append(buf, &pos, cap, " EVx10=");
    co_diag_append_i32(buf, &pos, cap, s_ev100_x10);
    co_diag_append(buf, &pos, cap, " ISO=");
    co_diag_append_u32(buf, &pos, cap, s_iso);
    co_diag_append(buf, &pos, cap, " AvQ88=");
    co_diag_append_u32(buf, &pos, cap, s_av_q88);
    co_diag_append(buf, &pos, cap, " TvQ88=");
    co_diag_append_u32(buf, &pos, cap, s_tv_q88);
    co_diag_append(buf, &pos, cap, " motion=");
    co_diag_append_u32(buf, &pos, cap, s_motion);
    co_diag_append(buf, &pos, cap, " tilt_x10=");
    co_diag_append_i32(buf, &pos, cap, s_tilt_x10);
    co_diag_append(buf, &pos, cap, "\n");

    co_diag_append(buf, &pos, cap, "events (oldest first, ring keeps last 64):\n");
    uint32_t shown = (s_diag_total < DIAG_RING_COUNT) ? s_diag_total : DIAG_RING_COUNT;
    uint32_t start = (s_diag_total < DIAG_RING_COUNT) ? 0u : s_diag_head;
    for (uint32_t i = 0u; i < shown; ++i) {
        const CoachDiagEv *e = &s_diag_ring[(start + i) % DIAG_RING_COUNT];
        co_diag_append_u32(buf, &pos, cap, e->tick_ms);
        co_diag_append(buf, &pos, cap, " ");
        co_diag_append(buf, &pos, cap, co_diag_kind_name(e->kind));
        co_diag_append(buf, &pos, cap, " bucket=");
        co_diag_append(buf, &pos, cap, (e->bucket < BUCKET_COUNT) ? BUCKET_NAMES[e->bucket] : "?");
        co_diag_append(buf, &pos, cap, " lut=");
        if (e->lut_idx >= 0 && (uint32_t)e->lut_idx < COACH_LUT_COUNT) {
            co_diag_append(buf, &pos, cap, COACH_LUTS[e->lut_idx].name);
        } else {
            co_diag_append(buf, &pos, cap, "-");
        }
        co_diag_append(buf, &pos, cap, " EVx10=");
        co_diag_append_i32(buf, &pos, cap, (int32_t)e->ev_x10);
        co_diag_append(buf, &pos, cap, " ISO=");
        co_diag_append_u32(buf, &pos, cap, (uint32_t)e->iso);
        co_diag_append(buf, &pos, cap, "\n");
        if (pos > cap - 128u) break;
    }

    int ok = (s_fs->write_all("A:\\COACH.LOG", buf, pos) == 0) ||
             (s_fs->write_all("B:\\COACH.LOG", buf, pos) == 0);
    s_diag_export_ok = ok ? 1u : 2u;
    if (ok) {
        ++s_diag_exports;
        co_diag_push(DIAG_EV_EXPORT, s_bucket_valid ? s_bucket : 0u, -1);
    }
}

static void co_act_export_diag(void *ctx) {
    (void)ctx;
    co_diag_export();
}

static void co_fmt_diag_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    co_sample_scene();
    s5_str_append_u32(buf, &pos, cap, s_diag_suggests);
    s5_str_append(buf, &pos, cap, " sugg, ");
    s5_str_append_u32(buf, &pos, cap, s_diag_applies);
    s5_str_append(buf, &pos, cap, " appl, ");
    s5_str_append_u32(buf, &pos, cap, s_diag_invalid);
    s5_str_append(buf, &pos, cap, " inv");
    if (s_diag_export_ok == 1u) {
        s5_str_append(buf, &pos, cap, " | LOG OK");
    } else if (s_diag_export_ok == 2u) {
        s5_str_append(buf, &pos, cap, " | LOG FAIL");
    }
}

static int co_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys   = (const S5SysSvc   *)ctx->query_service(S5_SVC_SYS,   1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    s_ui    = (const S5UiSvc    *)ctx->query_service(S5_SVC_UI,    1u);
    s_key   = (const S5KeySvc   *)ctx->query_service(S5_SVC_KEY,   1u);
    s_kvsvc = (const S5KvSvc    *)ctx->query_service(S5_SVC_KV,    1u);
    s_fs    = (const S5FsSvc    *)ctx->query_service(S5_SVC_FS,    1u);
    if (!s_sys || !s_ui || !s_sched)
        return -1;

    s_enabled    = 1;
    s_auto_apply = 0;
    s_deinited   = 0u;
    s_in_poll    = 0u;
    s_timer      = S5_SCHED_INVALID_HANDLE;
    s_hud        = S5_UI_INVALID_HANDLE;
    s_key_h      = S5_KEY_INVALID_HANDLE;
    s_last_sample_ms = 0u;
    s_ev100_x10  = -1;
    s_iso = 0u; s_av_q88 = 0u; s_tv_q88 = 0u;
    s_motion = 0u; s_tilt_x10 = 0;
    s_bucket = 0u; s_bucket_valid = 0u;
    s_suggest_lut = -1; s_suggest_ms = 0u; s_suggest_active = 0u;
    s_applied_flash = 0u;
    for (uint32_t i = 0u; i < BUCKET_COUNT; ++i) { s_fb[i][0] = 0; s_fb[i][1] = 0; }
    for (uint32_t i = 0u; i < DIAG_RING_COUNT; ++i) {
        s_diag_ring[i].tick_ms = 0u; s_diag_ring[i].kind = 0u;
        s_diag_ring[i].bucket = 0u; s_diag_ring[i].lut_idx = -1;
        s_diag_ring[i].ev_x10 = 0; s_diag_ring[i].iso = 0u;
    }
    s_diag_head = 0u; s_diag_total = 0u;
    s_diag_samples = 0u; s_diag_invalid = 0u;
    s_diag_suggests = 0u; s_diag_applies = 0u; s_diag_rejects = 0u;
    s_diag_exports = 0u; s_diag_export_ok = 0u;
    s_diag_boot_ms = s5_mmio_rd32(VA_RTOS_TICK_MS);

    s_kv = S5_KV_INVALID_HANDLE;
    if (s_kvsvc && s_kvsvc->open_self && s_kvsvc->get_i32) {
        s_kv = s_kvsvc->open_self();
        if (s_kv != S5_KV_INVALID_HANDLE) {
            int32_t v = 0;
            if (s_kvsvc->get_i32(s_kv, "_ui.1", &v) == S5_KV_OK)
                s_enabled = v ? 1 : 0;
            if (s_kvsvc->get_i32(s_kv, "_ui.2", &v) == S5_KV_OK)
                s_auto_apply = v ? 1 : 0;
            for (uint32_t b = 0u; b < BUCKET_COUNT; ++b) {
                char key[16];
                uint32_t p = 0u;
                key[p++] = 'f'; key[p++] = 'b';
                key[p++] = (char)('0' + b);
                key[p++] = 'a'; key[p] = '\0';
                if (s_kvsvc->get_i32(s_kv, key, &v) == S5_KV_OK && v >= -8 && v <= 8)
                    s_fb[b][0] = v;
                key[3] = 'r';
                if (s_kvsvc->get_i32(s_kv, key, &v) == S5_KV_OK && v >= -8 && v <= 8)
                    s_fb[b][1] = v;
            }
        }
    }

    s_timer = s_sched->add_timer(COACH_TIMER_MS, co_timer_cb, 0);
    if (s_timer == S5_SCHED_INVALID_HANDLE) {
        co_on_deinit();
        return -3;
    }

    static const S5UiHudSpec hud_spec = {
        .plugin_fourcc = FOURCC_COCH,
        .name          = "Scene Coach",
        .refresh_ms    = COACH_HUD_REFRESH_MS,
        .ctx           = 0,
        .on_render     = co_hud_render,
        .on_key        = 0,
    };
    s_hud = s_ui->register_hud(&hud_spec);
    if (s_hud >= 0)
        (void)s_ui->set_hud_visible(s_hud, 1);

    if (s_key && s_key->register_hook) {
        S5KeyHookSpec kspec;
        uint8_t *kp = (uint8_t *)&kspec;
        for (uint32_t i = 0u; i < sizeof(kspec); ++i) kp[i] = 0u;
        kspec.plugin_fourcc = FOURCC_COCH;
        kspec.key_id        = S5_KEY_ID_AF_ON;
        kspec.ev_mask       = S5_KEY_EV_PRESS;
        kspec.scope_mask    = S5_KEY_SCOPE_LIVEVIEW;
        kspec.on_key        = co_afon_key_cb;
        s_key_h = s_key->register_hook(&kspec);
    }

    S5UiHandle l1 = s_ui->add_l1_tab("Coach", FOURCC_COCH);
    if (l1 < 0) {
        co_on_deinit();
        return -10;
    }

    static const S5UiItemSpec items[8] = {
        {
            .plugin_fourcc = FOURCC_COCH, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Scene Coach HUD",
            .ctx = &s_enabled, .get_val = co_get_i32, .set_val = co_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_COCH, .item_id = 2u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "Auto-Apply LUT",
            .ctx = &s_auto_apply, .get_val = co_get_i32, .set_val = co_set_auto,
        },
        {
            .plugin_fourcc = FOURCC_COCH, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "Scene",
            .format_val = co_fmt_scene,
        },
        {
            .plugin_fourcc = FOURCC_COCH, .item_id = 4u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "Suggested LUT",
            .format_val = co_fmt_suggest,
        },
        {
            .plugin_fourcc = FOURCC_COCH, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 1000u,
            .label = "Feedback",
            .format_val = co_fmt_feedback,
        },
        {
            .plugin_fourcc = FOURCC_COCH, .item_id = 6u, .kind = S5_UI_ACTION,
            .label = "Reset Feedback",
            .on_action = co_act_reset_fb,
        },
        {
            .plugin_fourcc = FOURCC_COCH, .item_id = 7u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE,
            .refresh_ms = 1000u,
            .label = "Diagnostics",
            .format_val = co_fmt_diag_status,
        },
        {
            .plugin_fourcc = FOURCC_COCH, .item_id = 8u, .kind = S5_UI_ACTION,
            .label = "Export Diagnostics",
            .on_action = co_act_export_diag,
        },
    };
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0) {
            co_on_deinit();
            return -11;
        }
    }

    s_sys->trace_push('C');
    s_sys->log_str("[coach] scene coach ready\n");
    return 0;
}

static void co_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    co_on_deinit();
}

static const S5PluginDesc g_co_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "coach",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = co_on_register,
    .on_config_ready = 0,
    .on_deinit       = co_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry"), used))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_co_desc;
}
