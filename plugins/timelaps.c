/* DC-S5 V2.90 native time-lapse exposure for the Luminol SD plugin ABI. */
#include <stddef.h>
#define S5_FIRMWARE_POINTER_CALLS
#include "s5_plugin_abi.h"
#include "s5_sdk.h"
#include "s5_sync.h"
#include "common/s5_bits.h"
#include "common/s5_str.h"
#include "tlae_inc/s5_tl_exposure.h"

#define TL_FOURCC 0x45414C54u /* TLAE */
#define TL_STATE_CALL 0x066AB30Cu
#define TL_RELEASE_CALL 0x066ABF9Au
#define TL_RECORD_AE_CALL 0x0671051Au

#define TL_DRIVE_MODE 0x08CC84E1u
#define TL_TYPE 0x08CC5944u
#define TL_RUN_STATE 0x08CC1C4Du
#define TL_RUN_PHASE 0x08CC1C4Eu
#define TL_INTERVAL_HOURS 0x08CC1C4Fu
#define TL_INTERVAL_MINUTES 0x08CC1C50u
#define TL_INTERVAL_SECONDS 0x08CC1C51u
#define TL_FIXED_INTERVAL 0x08CC5817u
#define TL_START_MODE 0x08CC1C60u
#define TL_RELEASE_ACTIVE 0x08AA0E42u
#define TL_STATE_READY 1u
#define TL_STATE_RUNNING 2u
#define TL_USER_ISO 0x08CC4B6Au
#define TL_ISO_BASE 0x08B44242u
#define TL_PREVIEW_TV 0x08B44272u
#define TL_PREVIEW_SV_REL 0x08B442A8u

#define AE_CONTEXT_MODE 0x1F0u
#define AE_CONTEXT_APERTURE 0x1D0u
#define AE_CONTEXT_METER_VALID 0xB7Cu
#define AE_CONTEXT_METER_BLANK 0xB7Eu
#define AE_APERTURE_PRIORITY 0x10u
#define AE_AUTO_ISO 0u

#define EDITOR_EGL_HEIGHT 0x3056u
#define EDITOR_EGL_DRAW 0x3059u
#define EDITOR_VG_MATRIX_MODE 0x1100u
#define EDITOR_VG_PATH_MATRIX 0x1400u
#define EDITOR_VG_STROKE 1u
#define EDITOR_VG_FILL 2u

static const S5TrEntry k_timelaps_tr[] = {
    TRANSLATION("tl.ed_back",     S5_LANG_EN, "SET / Delete  Back"),
    TRANSLATION("tl.ed_back",     S5_LANG_ZH, "SET / 删除键  返回"),
    TRANSLATION("tl.ed_dec",      S5_LANG_EN, "←  Decrease"),
    TRANSLATION("tl.ed_dec",      S5_LANG_ZH, "←  减少"),
    TRANSLATION("tl.ed_faster",   S5_LANG_EN, "←  Faster"),
    TRANSLATION("tl.ed_faster",   S5_LANG_ZH, "←  更快"),
    TRANSLATION("tl.ed_hint_fr",  S5_LANG_EN, "Switches after consecutive EV diff"),
    TRANSLATION("tl.ed_hint_fr",  S5_LANG_ZH, "曝光差连续达标才切换"),
    TRANSLATION("tl.ed_inc",      S5_LANG_EN, "Increase  →"),
    TRANSLATION("tl.ed_inc",      S5_LANG_ZH, "增加  →"),
    TRANSLATION("tl.ed_limit",    S5_LANG_EN, "Limit reached"),
    TRANSLATION("tl.ed_limit",    S5_LANG_ZH, "已到可调边界"),
    TRANSLATION("tl.ed_slower",   S5_LANG_EN, "Slower  →"),
    TRANSLATION("tl.ed_slower",   S5_LANG_ZH, "更慢  →"),
    TRANSLATION("tl.frame_1",     S5_LANG_EN, " frame"),
    TRANSLATION("tl.frame_1",     S5_LANG_ZH, " 帧"),
    TRANSLATION("tl.frame_n",     S5_LANG_EN, " frames"),
    TRANSLATION("tl.frame_n",     S5_LANG_ZH, " 帧"),
    TRANSLATION("tl.iso_max",     S5_LANG_EN, "Max ISO"),
    TRANSLATION("tl.iso_max",     S5_LANG_ZH, "最高ISO"),
    TRANSLATION("tl.iso_min",     S5_LANG_EN, "Min ISO"),
    TRANSLATION("tl.iso_min",     S5_LANG_ZH, "最低ISO"),
    TRANSLATION("tl.l2_rules",    S5_LANG_EN, "AE Rules"),
    TRANSLATION("tl.l2_rules",    S5_LANG_ZH, "曝光规则"),
    TRANSLATION("tl.pol_iso",     S5_LANG_EN, "ISO Priority"),
    TRANSLATION("tl.pol_iso",     S5_LANG_ZH, "ISO优先"),
    TRANSLATION("tl.pol_shutter", S5_LANG_EN, "Shutter Priority"),
    TRANSLATION("tl.pol_shutter", S5_LANG_ZH, "快门优先"),
    TRANSLATION("tl.pol_stock",   S5_LANG_EN, "Stock AE"),
    TRANSLATION("tl.pol_stock",   S5_LANG_ZH, "原厂自动曝光"),
    TRANSLATION("tl.policy",      S5_LANG_EN, "AE Policy"),
    TRANSLATION("tl.policy",      S5_LANG_ZH, "曝光策略"),
    TRANSLATION("tl.sh_max",      S5_LANG_EN, "Slowest Shutter"),
    TRANSLATION("tl.sh_max",      S5_LANG_ZH, "最慢快门"),
    TRANSLATION("tl.sh_min",      S5_LANG_EN, "Fastest Shutter"),
    TRANSLATION("tl.sh_min",      S5_LANG_ZH, "最快快门"),
    TRANSLATION("tl.sw_ev",       S5_LANG_EN, "Switch EV Diff"),
    TRANSLATION("tl.sw_ev",       S5_LANG_ZH, "切换曝光差"),
    TRANSLATION("tl.sw_frames",   S5_LANG_EN, "Switch Frames"),
    TRANSLATION("tl.sw_frames",   S5_LANG_ZH, "切换连续帧数"),
    TRANSLATION("tl.tab",         S5_LANG_EN, "Timelapse AE"),
    TRANSLATION("tl.tab",         S5_LANG_ZH, "延时曝光"),
    TRANSLATION("tl.u_frame_1",   S5_LANG_EN, "frame"),
    TRANSLATION("tl.u_frame_1",   S5_LANG_ZH, "帧"),
    TRANSLATION("tl.u_frame_n",   S5_LANG_EN, "frames"),
    TRANSLATION("tl.u_frame_n",   S5_LANG_ZH, "帧"),
    TRANSLATION("tl.u_sec",       S5_LANG_EN, "s"),
    TRANSLATION("tl.u_sec",       S5_LANG_ZH, "秒"),
};

/* 0x064AED94 fills these fields in the stock AE input block. The following
 * packet starts at +0xa4. Av, Tv and Sv entries are signed Q8 values. */
typedef union {
    uint32_t words[0xA4 / 4];
    uint8_t bytes[0xA4];
    int16_t ev[0xA4 / 2];
} NativeAeParams;

enum {
    NATIVE_METER_PROGRAM = 0x0C,
    NATIVE_PROGRAM = 0x0D,
    NATIVE_ISO_PROGRAM = 0x0E,
    NATIVE_SHUTTER_OVERRIDE = 0x11,
    NATIVE_SHUTTER_COMPENSATION = 0x1D,
    NATIVE_AV_MIN = 0x60 / 2,
    NATIVE_AV_MAX = 0x62 / 2,
    NATIVE_SV_MIN = 0x6A / 2,
    NATIVE_SV_MAX = 0x6C / 2,
    NATIVE_TV_MIN = 0x72 / 2,
    NATIVE_TV_MAX = 0x74 / 2,
};

enum {
    FACTORY_AE,
    ISO_FIRST,
    SHUTTER_FIRST,
};

typedef void (*NativeRecordAe)(
    const uint8_t *ctx, const NativeAeParams *params, const void *meter_packet,
    int32_t meter, int16_t *av, int16_t *tv, int16_t *sv, void *aux_a,
    void *aux_b, const int16_t *tv_floor, int16_t *tv_before_correction,
    int16_t *tv_correction, uint8_t *correction_flag);

static void (*s_next_state)(uint32_t state);
static void (*s_next_release)(uint32_t event);
static NativeRecordAe s_next_record_ae;
static const S5UiSvc *s_ui;
static const S5SysSvc *s_sys;
static const S5KvSvc *s_kv;
static S5KvHandle s_kv_h = S5_KV_INVALID_HANDLE;
static S5IrqSpinlock s_release_lock = S5_IRQ_SPINLOCK_INIT;
static S5TryLock s_planner_lock = S5_TRYLOCK_INIT;
static uint32_t s_hooks_in_flight;
static S5UiHandle s_settings_page;
static S5UiHandle s_editor_hud;
static const S5UiItemSpec *s_edited_item;
static bool s_editor_at_limit;
static uint32_t s_sequence_epoch;
static uint32_t s_release_epoch;
static uint32_t s_release_serial;
static uint32_t s_immediate_release;
static bool s_run_started_now;
static uint32_t s_enabled;

static int32_t s_policy = FACTORY_AE;
static int32_t s_iso_min = S5_TL_ISO_MIN_STEP;
static int32_t s_iso_max = S5_TL_ISO_MAX_STEP;
static int32_t s_shutter_min = S5_TL_SHUTTER_MIN_STEP;
static int32_t s_shutter_max = S5_TL_SHUTTER_MAX_STEP;
static int32_t s_switch_error = 1;
static int32_t s_switch_frames = 1;

/* The record AE hook owns this frame under s_planner_lock. The interval
 * hooks publish the release identity separately under s_release_lock. */
typedef struct {
    uint32_t epoch;
    uint32_t release;
    int16_t aperture;
    S5TlAeSequence sequence;
    S5TlAeExposure exposure;
    int16_t meter_q8;
    int16_t target_steps;
    int16_t residual_steps;
    bool meter_usable;
    bool before_start;
} TimeLapseFrame;

static TimeLapseFrame s_frame;

static uint8_t native_u8(uintptr_t address)
{
    return *(const volatile uint8_t *)address;
}

static int16_t native_ev(uintptr_t address)
{
    return *(const volatile int16_t *)address;
}

static bool timelapse_selected(void)
{
    return native_u8(TL_DRIVE_MODE) == 5 && native_u8(TL_TYPE) == 0;
}

static bool start_now_phase(void)
{
    return native_u8(TL_RUN_PHASE) == 0 && native_u8(TL_START_MODE) == 0;
}

static void publish_release(bool immediate)
{
    s_immediate_release = immediate;
    ++s_release_serial;
    s_release_epoch = s_sequence_epoch;
}

static void on_interval_state(uint32_t state)
{
    __atomic_add_fetch(&s_hooks_in_flight, 1u, __ATOMIC_ACQ_REL);
    /* The caller has already stored the new state. Re-arm on start or resume. */
    if (state == TL_STATE_RUNNING && __atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
        const uint32_t irq = s5_irq_lock_acquire(&s_release_lock);
        ++s_sequence_epoch;
        /* Commit the release identity anticipated by the first record AE. */
        s_run_started_now = timelapse_selected() && start_now_phase();
        if (s_run_started_now)
            publish_release(true);
        s5_irq_lock_release(&s_release_lock, irq);
    }
    s_next_state(state);
    __atomic_sub_fetch(&s_hooks_in_flight, 1u, __ATOMIC_RELEASE);
}

static void on_interval_release(uint32_t event)
{
    __atomic_add_fetch(&s_hooks_in_flight, 1u, __ATOMIC_ACQ_REL);
    /* The stock scheduler sets TL_RELEASE_ACTIVE and posts this for each S2
     * release. Advance before dispatch, which can wake the capture task. */
    if (event == 0x0F000018u && __atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE)) {
        const uint32_t irq = s5_irq_lock_acquire(&s_release_lock);
        if (timelapse_selected() && native_u8(TL_RUN_STATE) == TL_STATE_RUNNING)
            publish_release(false);
        s5_irq_lock_release(&s_release_lock, irq);
    }
    s_next_release(event);
    __atomic_sub_fetch(&s_hooks_in_flight, 1u, __ATOMIC_RELEASE);
}

static int32_t get_setting(void *ctx)
{
    return __atomic_load_n((const int32_t *)ctx, __ATOMIC_RELAXED);
}

static void set_setting(void *ctx, int32_t value)
{
    __atomic_store_n((int32_t *)ctx, value, __ATOMIC_RELAXED);
}

static bool same_config(const S5TlAeConfig *a, const S5TlAeConfig *b)
{
    return a->priority == b->priority && a->iso.min == b->iso.min &&
           a->iso.max == b->iso.max && a->shutter.min == b->shutter.min &&
           a->shutter.max == b->shutter.max && a->switch_error == b->switch_error &&
           a->switch_frames == b->switch_frames;
}

static uint32_t fixed_interval_ms(void)
{
    return 1000u * (3600u * native_u8(TL_INTERVAL_HOURS) +
                    60u * native_u8(TL_INTERVAL_MINUTES) +
                    native_u8(TL_INTERVAL_SECONDS));
}

static bool prepare_frame(const uint8_t *ctx, const NativeAeParams *params,
                          int32_t meter, int16_t iso_base, TimeLapseFrame *frame)
{
    const int32_t policy = get_setting(&s_policy);
    if (policy == FACTORY_AE || !__atomic_load_n(&s_enabled, __ATOMIC_ACQUIRE) ||
        !timelapse_selected() || ctx[AE_CONTEXT_MODE] != AE_APERTURE_PRIORITY)
        return false;

    /* A Start Now shot can freeze record AE while the scheduler is still
     * ready. Use the identity that the state callback will publish. */
    const bool frozen_meter = params->bytes[NATIVE_METER_PROGRAM] == 2;
    const uint32_t irq = s5_irq_lock_acquire(&s_release_lock);
    const uint8_t state = native_u8(TL_RUN_STATE);
    const bool before_start = state == TL_STATE_READY && frozen_meter && start_now_phase();
    const bool released = state == TL_STATE_RUNNING && s_release_epoch == s_sequence_epoch &&
        (native_u8(TL_RELEASE_ACTIVE) != 0 || (s_immediate_release && start_now_phase()));
    const bool run_started_now = s_run_started_now;
    frame->epoch = before_start ? s_sequence_epoch + 1u : s_release_epoch;
    frame->release = s_release_serial + (uint32_t)before_start;
    s5_irq_lock_release(&s_release_lock, irq);
    if (frame->epoch == 0u || (!before_start && !released))
        return false;

    /* The previous attempt can be abandoned before the native state changes.
     * Replan each pre-start call without advancing the consecutive-frame count. */
    frame->before_start = before_start;
    if (before_start && s_frame.epoch == frame->epoch)
        s_frame.epoch = 0u;

    /* 0x0645E4EC publishes the selected still ISO here. The AE settings
     * block's +0x15 holds the Auto ISO ceiling, which is often numeric. */
    if (native_u8(TL_USER_ISO) != AE_AUTO_ISO ||
        (params->bytes[NATIVE_PROGRAM] != 3 && params->bytes[NATIVE_PROGRAM] != 6) ||
        params->bytes[NATIVE_SHUTTER_OVERRIDE] != 0 ||
        params->bytes[NATIVE_SHUTTER_COMPENSATION] != 0)
        return false;

    const bool interval_fixed = native_u8(TL_FIXED_INTERVAL) == 1;
    const uint32_t interval_ms = interval_fixed ? fixed_interval_ms() : 0u;
    if (interval_fixed && interval_ms == 0u)
        return false;

    S5TlAeConfig config = {
        .priority = policy == ISO_FIRST ? S5_TL_AE_ISO_FIRST : S5_TL_AE_SHUTTER_FIRST,
        .iso = {(int16_t)get_setting(&s_iso_min), (int16_t)get_setting(&s_iso_max)},
        .shutter = {(int16_t)get_setting(&s_shutter_min),
                    (int16_t)get_setting(&s_shutter_max)},
        .switch_error = (uint16_t)get_setting(&s_switch_error),
        .switch_frames = (uint16_t)get_setting(&s_switch_frames),
    };
    if (!s5_tl_native_limits(&config, iso_base, params->ev[NATIVE_SV_MIN],
                            params->ev[NATIVE_SV_MAX], params->ev[NATIVE_TV_MIN],
                            params->ev[NATIVE_TV_MAX], interval_ms))
        return false;

    frame->aperture = *(const int16_t *)(ctx + AE_CONTEXT_APERTURE);
    if (frame->aperture < params->ev[NATIVE_AV_MIN] ||
        frame->aperture > params->ev[NATIVE_AV_MAX])
        return false;

    S5TlAeExposure held;
    if (s_frame.epoch == frame->epoch && (!s_frame.before_start || run_started_now) &&
        s_frame.aperture == frame->aperture &&
        same_config(&s_frame.sequence.config, &config)) {
        if (s_frame.release == frame->release && s_frame.meter_usable) {
            *frame = s_frame;
            return true;
        }
        frame->sequence = s_frame.sequence;
        if (frame->release - s_frame.release > 1u)
            s5_tl_ae_metering_gap(&frame->sequence);
        held = s_frame.exposure;
    } else {
        const S5TlAeExposure preview = {
            .iso = s5_tl_from_native_ev(native_ev(TL_PREVIEW_SV_REL)),
            .shutter = s5_tl_from_native_ev(-native_ev(TL_PREVIEW_TV)),
        };
        if (!s5_tl_ae_start(&frame->sequence, config, preview))
            return false;
        held.iso = s5_tl_ae_clamp(preview.iso, config.iso);
        held.shutter = s5_tl_ae_clamp(preview.shutter, config.shutter);
    }

    /* Stock meter program 2 freezes the last measured brightness during
     * release, including when the sensor no longer marks live view as ready. */
    const bool live_meter = ctx[AE_CONTEXT_METER_VALID] == 1 && ctx[AE_CONTEXT_METER_BLANK] == 0;
    const bool meter_in_range = meter > INT16_MIN && meter < INT16_MAX;
    frame->meter_usable = (frozen_meter || live_meter) && meter_in_range;
    frame->meter_q8 = meter_in_range ? (int16_t)meter : INT16_MIN;
    if (!frame->meter_usable) {
        s5_tl_ae_metering_gap(&frame->sequence);
        frame->exposure = held;
        frame->target_steps = (int16_t)(held.iso + held.shutter);
        frame->residual_steps = 0;
        return true;
    }

    /* Stock 0x067122A4 uses Sv = Av + Tv + minSv - meter. Remove the
     * ISO 100 base and reverse Tv to get the planner's combined target. */
    const int32_t required_ev = frame->aperture + params->ev[NATIVE_SV_MIN] -
                                meter - iso_base;
    frame->target_steps = s5_tl_from_native_ev(required_ev);
    const S5TlAePlan plan = s5_tl_ae_plan(&frame->sequence, frame->target_steps);
    frame->exposure = plan.exposure;
    frame->residual_steps = (int16_t)plan.remaining_error;
    return true;
}

static void record_ae(const uint8_t *ctx, const NativeAeParams *params,
                      const void *meter_packet, int32_t meter, int16_t *av,
                      int16_t *tv, int16_t *sv, void *aux_a, void *aux_b,
                      const int16_t *tv_floor, int16_t *tv_before_correction,
                      int16_t *tv_correction, uint8_t *correction_flag)
{
    __atomic_add_fetch(&s_hooks_in_flight, 1u, __ATOMIC_ACQ_REL);
    bool applied = false;
    if (s5_trylock_acquire(&s_planner_lock)) {
        TimeLapseFrame frame;
        const int16_t iso_base = native_ev(TL_ISO_BASE);
        if (prepare_frame(ctx, params, meter, iso_base, &frame)) {
            NativeAeParams limited;
            for (size_t i = 0; i < sizeof(limited.words) / sizeof(limited.words[0]); ++i)
                limited.words[i] = params->words[i];
            const int16_t chosen_tv = s5_tl_native_tv(frame.exposure.shutter);
            const int16_t chosen_sv = (int16_t)(iso_base + s5_tl_native_sv(frame.exposure.iso));
            limited.ev[NATIVE_SV_MIN] = chosen_sv;
            limited.ev[NATIVE_SV_MAX] = chosen_sv;
            limited.ev[NATIVE_TV_MIN] = chosen_tv;
            limited.ev[NATIVE_TV_MAX] = chosen_tv;
            /* Both native clamps constrain the direct Auto ISO solver to the
             * plan. Keep the metered value relative to its Sv floor. */
            limited.bytes[NATIVE_ISO_PROGRAM] = 4;
            const int32_t adjusted_meter = frame.meter_usable
                ? meter + chosen_sv - params->ev[NATIVE_SV_MIN]
                : frame.aperture + chosen_tv;
            s_next_record_ae(ctx, &limited, meter_packet, adjusted_meter, av, tv, sv,
                             aux_a, aux_b, &chosen_tv, tv_before_correction,
                             tv_correction, correction_flag);
            applied = *av == frame.aperture && *tv == chosen_tv && *sv == chosen_sv;
            if (applied)
                s_frame = frame;
        }
        s5_trylock_release(&s_planner_lock);
    }

    /* The caller still packs the native exposure timing and sensor gain. */
    if (!applied)
        s_next_record_ae(ctx, params, meter_packet, meter, av, tv, sv, aux_a, aux_b,
                         tv_floor, tv_before_correction, tv_correction, correction_flag);
    __atomic_sub_fetch(&s_hooks_in_flight, 1u, __ATOMIC_RELEASE);
}

static int32_t clamp_setting(int32_t value, int32_t min, int32_t max)
{
    return s5_tl_ae_clamp(value, (S5TlAeRange){(int16_t)min, (int16_t)max});
}

static void set_policy(void *ctx, int32_t value)
{
    set_setting(ctx, value >= FACTORY_AE && value <= SHUTTER_FIRST ? value : FACTORY_AE);
}

static void set_switch_error(void *ctx, int32_t value)
{
    set_setting(ctx, clamp_setting(value, 0, 18));
}

static void set_switch_frames(void *ctx, int32_t value)
{
    set_setting(ctx, clamp_setting(value, 1, 99));
}

static void set_iso_min(void *ctx, int32_t value)
{
    set_setting(ctx, clamp_setting(value, S5_TL_ISO_MIN_STEP, get_setting(&s_iso_max)));
}

static void set_iso_max(void *ctx, int32_t value)
{
    set_setting(ctx, clamp_setting(value, get_setting(&s_iso_min), S5_TL_ISO_MAX_STEP));
}

static void set_shutter_min(void *ctx, int32_t value)
{
    set_setting(ctx, clamp_setting(value, S5_TL_SHUTTER_MIN_STEP, get_setting(&s_shutter_max)));
}

static void set_shutter_max(void *ctx, int32_t value)
{
    set_setting(ctx, clamp_setting(value, get_setting(&s_shutter_min), S5_TL_SHUTTER_MAX_STEP));
}

static void format_iso(void *ctx, char *buf, uint32_t len)
{
    static const uint16_t iso_values[] = {
        100, 125, 160, 200, 250, 320, 400, 500, 640, 800, 1000, 1250,
        1600, 2000, 2500, 3200, 4000, 5000, 6400, 8000, 10000, 12800,
        16000, 20000, 25600, 32000, 40000, 51200,
    };
    uint32_t pos = 0;
    s5_str_append_u32(buf, &pos, len, iso_values[get_setting(ctx)]);
}

static void format_shutter(void *ctx, char *buf, uint32_t len)
{
    static const char *const speeds[] = {
        "1/16000", "1/13000", "1/10000", "1/8000", "1/6400", "1/5000",
        "1/4000", "1/3200", "1/2500", "1/2000", "1/1600", "1/1250",
        "1/1000", "1/800", "1/640", "1/500", "1/400", "1/320", "1/250",
        "1/200", "1/160", "1/125", "1/100", "1/80", "1/60", "1/50", "1/40",
        "1/30", "1/25", "1/20", "1/15", "1/13", "1/10", "1/8", "1/6",
        "1/5", "1/4", "1/3.2", "1/2.5", "1/2", "1/1.6", "1/1.3",
        "1 s", "1.3 s", "1.6 s", "2 s", "2.5 s", "3.2 s", "4 s", "5 s",
        "6 s", "8 s", "10 s", "13 s", "15 s", "20 s", "25 s", "30 s",
        "40 s", "50 s", "60 s",
    };
    s5_strcpy_lim(buf, speeds[get_setting(ctx) - S5_TL_SHUTTER_MIN_STEP], len);
}

static void format_ev(void *ctx, char *buf, uint32_t len)
{
    const uint32_t steps = (uint32_t)get_setting(ctx);
    const uint32_t remainder = steps % 3u;
    uint32_t pos = 0;
    if (steps >= 3u || remainder == 0)
        s5_str_append_u32(buf, &pos, len, steps / 3u);
    if (steps >= 3u && remainder != 0)
        s5_str_append_ch(buf, &pos, len, '+');
    if (remainder != 0) {
        s5_str_append_u32(buf, &pos, len, remainder);
        s5_str_append(buf, &pos, len, "/3");
    }
    s5_str_append(buf, &pos, len, " EV");
}

static void format_frames(void *ctx, char *buf, uint32_t len)
{
    uint32_t pos = 0;
    const uint32_t frames = (uint32_t)get_setting(ctx);
    s5_str_append_u32(buf, &pos, len, frames);
    s5_str_append(buf, &pos, len, S5_UI_TR(s_ui, frames == 1u ? "tl.frame_1" : "tl.frame_n"));
}

static void edit_setting(void *ctx);

static const char *const s_policies[] = {
    "tl.pol_stock",
    "tl.pol_iso",
    "tl.pol_shutter",
};
static const S5UiItemSpec s_items[] = {
    {
        .plugin_fourcc = TL_FOURCC, .item_id = 1, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST, .label = "tl.policy",
        .enum_labels = s_policies, .enum_count = 3,
        .ctx = &s_policy, .get_val = get_setting, .set_val = set_policy,
    }, {
        .plugin_fourcc = TL_FOURCC, .item_id = 2, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "tl.iso_min",
        .int_min = S5_TL_ISO_MIN_STEP, .int_max = S5_TL_ISO_MAX_STEP,
        .int_step = 1, .format_val = format_iso, .on_action = edit_setting,
        .ctx = &s_iso_min, .get_val = get_setting, .set_val = set_iso_min,
    }, {
        .plugin_fourcc = TL_FOURCC, .item_id = 3, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "tl.iso_max",
        .int_min = S5_TL_ISO_MIN_STEP, .int_max = S5_TL_ISO_MAX_STEP,
        .int_step = 1, .format_val = format_iso, .on_action = edit_setting,
        .ctx = &s_iso_max, .get_val = get_setting, .set_val = set_iso_max,
    }, {
        .plugin_fourcc = TL_FOURCC, .item_id = 4, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "tl.sh_min",
        .int_min = S5_TL_SHUTTER_MIN_STEP, .int_max = S5_TL_SHUTTER_MAX_STEP,
        .int_step = 1, .format_val = format_shutter, .on_action = edit_setting,
        .ctx = &s_shutter_min, .get_val = get_setting, .set_val = set_shutter_min,
    }, {
        .plugin_fourcc = TL_FOURCC, .item_id = 5, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "tl.sh_max",
        .int_min = S5_TL_SHUTTER_MIN_STEP, .int_max = S5_TL_SHUTTER_MAX_STEP,
        .int_step = 1, .format_val = format_shutter, .on_action = edit_setting,
        .ctx = &s_shutter_max, .get_val = get_setting, .set_val = set_shutter_max,
    }, {
        .plugin_fourcc = TL_FOURCC, .item_id = 6, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "tl.sw_ev",
        .int_min = 0, .int_max = 18, .int_step = 1,
        .ctx = &s_switch_error, .get_val = get_setting, .set_val = set_switch_error,
        .format_val = format_ev, .on_action = edit_setting,
    }, {
        .plugin_fourcc = TL_FOURCC, .item_id = 7, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST, .label = "tl.sw_frames",
        .int_min = 1, .int_max = 99, .int_step = 1,
        .ctx = &s_switch_frames, .get_val = get_setting, .set_val = set_switch_frames,
        .format_val = format_frames, .on_action = edit_setting,
    },
};

static int editor_key(void *ctx, uint32_t key)
{
    (void)ctx;
    const S5UiItemSpec *item = __atomic_load_n(&s_edited_item, __ATOMIC_ACQUIRE);
    if (!item)
        return 0;

    switch (key) {
    case S5_UI_KEY_CENTER:
    case S5_UI_KEY_SET:
    case S5_UI_KEY_Q_MENU:
    case S5_UI_KEY_DELETE:
    case S5_UI_KEY_DELETE_LONG:
        __atomic_store_n(&s_edited_item, NULL, __ATOMIC_RELEASE);
        s_ui->open(s_settings_page);
        (void)s_ui->set_hud_visible(s_editor_hud, 0);
        return 1;
    case S5_UI_KEY_SHUTTER_HALF:
    case S5_UI_KEY_SHUTTER_FULL:
        __atomic_store_n(&s_edited_item, NULL, __ATOMIC_RELEASE);
        (void)s_ui->set_hud_visible(s_editor_hud, 0);
        s_ui->close(1);
        return 0;
    case S5_UI_KEY_LEFT:
    case S5_UI_KEY_DIAL_L:
    case S5_UI_KEY_RIGHT:
    case S5_UI_KEY_DIAL_R:
        break;
    default:
        return 1;
    }

    const bool decrease = key == S5_UI_KEY_LEFT || key == S5_UI_KEY_DIAL_L;
    const int32_t previous = item->get_val(item->ctx);
    item->set_val(item->ctx, previous + (decrease ? -item->int_step : item->int_step));
    const bool at_limit = item->get_val(item->ctx) == previous;
    __atomic_store_n(&s_editor_at_limit, at_limit, __ATOMIC_RELAXED);
    if (!at_limit && s_kv && s_kv_h != S5_KV_INVALID_HANDLE && s_kv->set_i32 &&
        item->item_id >= 1u && item->item_id <= 7u) {
        char key[6] = { '_', 'u', 'i', '.', (char)('0' + item->item_id), '\0' };
        (void)s_kv->set_i32(s_kv_h, key, item->get_val(item->ctx));
    }
    return 1;
}

static uint32_t editor_coordinate_f32(int32_t value)
{
    union { float value; uint32_t bits; } coordinate = {.value = (float)value};
    return coordinate.bits;
}

static bool draw_editor_number(const char *number, int32_t x, int32_t y, int32_t scale)
{
    const uint32_t display = s5_fw_egl_get_current_display();
    const uint32_t surface = s5_fw_egl_get_current_surf(EDITOR_EGL_DRAW);
    int32_t surface_height = 0;
    if (!display || !surface ||
        !s_ui->fw_egl_query_surface(display, surface, EDITOR_EGL_HEIGHT, &surface_height) ||
        surface_height <= y || surface_height > 1200)
        return false;

    /* Scale the existing ASCII FDL face in OpenVG, keeping the native font size. */
    const uint8_t font[12] __attribute__((aligned(4))) = {26u, 26u};
    const uint32_t path = s5_fw_text_create_path(font, number);
    if (!path)
        return false;

    const int32_t old_mode = s5_fw_vg_geti(EDITOR_VG_MATRIX_MODE);
    const uint32_t fill = s5_fw_vg_get_paint(EDITOR_VG_FILL);
    const uint32_t stroke = s5_fw_vg_get_paint(EDITOR_VG_STROKE);
    uint32_t old_matrix[9];
    s5_fw_vg_seti(EDITOR_VG_MATRIX_MODE, EDITOR_VG_PATH_MATRIX);
    s5_fw_vg_get_matrix(old_matrix);
    s5_fw_vg_load_identity();
    s5_fw_vg_translate(editor_coordinate_f32(x), editor_coordinate_f32(surface_height - y));
    s5_fw_vg_scale(editor_coordinate_f32(scale), editor_coordinate_f32(-scale));
    const int32_t result = s5_fw_text_draw_path(font, path, 0xF0AD14FFu);
    s5_fw_text_release_path(path);
    s5_fw_vg_seti(EDITOR_VG_MATRIX_MODE, EDITOR_VG_PATH_MATRIX);
    s5_fw_vg_load_matrix(old_matrix);
    s5_fw_vg_set_paint(fill, EDITOR_VG_FILL);
    s5_fw_vg_set_paint(stroke, EDITOR_VG_STROKE);
    s5_fw_vg_seti(EDITOR_VG_MATRIX_MODE, old_mode);
    return result == 0;
}

static void render_editor(void *ctx, int32_t width, int32_t height)
{
    (void)ctx;
    const S5UiItemSpec *item = __atomic_load_n(&s_edited_item, __ATOMIC_ACQUIRE);
    if (!item || width < 320 || width > 4096 || height < 240 || height > 1200)
        return;

    char value[24];
    item->format_val(item->ctx, value, sizeof(value));
    for (char *p = value; *p; ++p) {
        if (*p == ' ') {
            *p = '\0';
            break;
        }
    }

    const int32_t panel_w = width >= 656 ? 620 : width - 36;
    const int32_t panel_h = height >= 304 ? 280 : height - 24;
    const int32_t x = (width - panel_w) / 2;
    const int32_t y = (height - panel_h) / 2;
    const bool shutter = item->ctx == &s_shutter_min || item->ctx == &s_shutter_max;
    const char *unit = shutter ? "tl.u_sec" : item->ctx == &s_switch_error ? "EV" :
                      item->ctx == &s_switch_frames
                          ? (get_setting(item->ctx) == 1 ? "tl.u_frame_1" : "tl.u_frame_n") : "";
    const int32_t unit_w = unit[0] ? s_ui->gfx_measure_text(0, unit) + 10 : 0;
    const int32_t value_w = s_ui->gfx_measure_text(0, value);
    const int32_t available = panel_w - 48 - unit_w;
    const int32_t scale = panel_h >= 260 && value_w <= available / 3 ? 3 : 2;
    const bool fits = value_w > 0 && value_w <= available / scale;
    const int32_t number_x = fits ? (width - scale * value_w - unit_w) / 2 : 0;
    const int32_t number_y = y + 53;
    const int32_t controls_y = y + panel_h - 76;
    const char *left = shutter ? "tl.ed_faster" : "tl.ed_dec";
    const char *right = shutter ? "tl.ed_slower" : "tl.ed_inc";
    const char *finish = "tl.ed_back";

    s_ui->gfx_fill_rrect(0, 0, width, height, 0, 0x08090bf0u);
    s_ui->gfx_fill_rrect(x, y, panel_w, panel_h, 12, 0x171a20ffu);
    s_ui->gfx_draw_text((width - s_ui->gfx_measure_text(0, item->label)) / 2,
                        y + 20, 0, S5_UI_COL_WHITE, item->label);
    if (fits && draw_editor_number(value, number_x, number_y, scale)) {
        if (unit[0])
            s_ui->gfx_draw_text(number_x + scale * value_w + 10, number_y + 20 * (scale - 1),
                                0, S5_UI_COL_MUTED, unit);
    } else {
        item->format_val(item->ctx, value, sizeof(value));
        s_ui->gfx_draw_text((width - s_ui->gfx_measure_text(0, value)) / 2,
                            number_y + 20, 0, S5_UI_COL_AMBER, value);
    }

    const char *hint = NULL;
    if (__atomic_load_n(&s_editor_at_limit, __ATOMIC_RELAXED))
        hint = "tl.ed_limit";
    else if (item->ctx == &s_switch_frames)
        hint = "tl.ed_hint_fr";
    if (hint)
        s_ui->gfx_draw_text((width - s_ui->gfx_measure_text(1, hint)) / 2,
                            controls_y - 32, 1, S5_UI_COL_MUTED, hint);

    s_ui->gfx_fill_rrect(x + 28, controls_y - 12, panel_w - 56, 1, 0, 0x383c45ffu);
    s_ui->gfx_draw_text(x + panel_w / 4 - s_ui->gfx_measure_text(0, left) / 2,
                        controls_y, 0, S5_UI_COL_WHITE, left);
    s_ui->gfx_draw_text(x + 3 * panel_w / 4 - s_ui->gfx_measure_text(0, right) / 2,
                        controls_y, 0, S5_UI_COL_WHITE, right);
    s_ui->gfx_draw_text((width - s_ui->gfx_measure_text(1, finish)) / 2,
                        controls_y + 38, 1, S5_UI_COL_MUTED, finish);
}

static void edit_setting(void *ctx)
{
    for (size_t i = 0; i < sizeof(s_items) / sizeof(s_items[0]); ++i) {
        if (s_items[i].ctx == ctx) {
            __atomic_store_n(&s_editor_at_limit, false, __ATOMIC_RELAXED);
            __atomic_store_n(&s_edited_item, &s_items[i], __ATOMIC_RELEASE);
            if (s_ui->set_hud_visible(s_editor_hud, 1) == 0)
                s_ui->close(0);
            else
                __atomic_store_n(&s_edited_item, NULL, __ATOMIC_RELEASE);
            return;
        }
    }
}

static bool stock_bl(uint32_t address, uint16_t first, uint16_t second)
{
    const volatile uint16_t *instruction = (const volatile uint16_t *)(uintptr_t)address;
    return instruction[0] == first && instruction[1] == second;
}

static void drain_hooks(void)
{
    /* Detaching a site cannot retire a call already executing on another core.
     * Each call here returns synchronously and never waits on the plugin manager. */
    while (__atomic_load_n(&s_hooks_in_flight, __ATOMIC_ACQUIRE))
        s_sys->yield_ms(1u);
}

static void timelapse_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason)
{
    (void)ctx;
    __atomic_store_n(&s_enabled, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_edited_item, NULL, __ATOMIC_RELEASE);
    s5_dsb_sy();
    /* Hot unload detaches owner hooks before calling us. Power-off is a
     * non-blocking teardown with no plugin heap or worker to release. */
    if (reason == S5_DEINIT_UNLOAD)
        drain_hooks();
}

static int timelapse_on_register(const S5PluginCtx *ctx)
{
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    const S5UiSvc *ui = ctx->query_service(S5_SVC_UI, 1u);
    const S5HookSvc *hook = ctx->query_service(S5_SVC_HOOK, 1u);
    const S5SysSvc *sys = ctx->query_service(S5_SVC_SYS, 1u);
    if (!ui || ui->struct_size < offsetof(S5UiSvc, close) + sizeof(ui->close) ||
        !hook || hook->struct_size < offsetof(S5HookSvc, hook_remove) + sizeof(hook->hook_remove) ||
        !sys || sys->struct_size < offsetof(S5SysSvc, log_str) + sizeof(sys->log_str))
        return -1;

    if (!stock_bl(TL_STATE_CALL, 0xF5B1u, 0xFDE3u) ||
        !stock_bl(TL_RELEASE_CALL, 0xF012u, 0xF899u) ||
        !stock_bl(TL_RECORD_AE_CALL, 0xF7FFu, 0xF95Bu)) {
        S5_SYS_LOG(sys, "[timelaps] stock exposure sites differ\n");
        return -2;
    }

    s_sys = sys;
    s_ui = ui;
    s_kv = ctx->query_service(S5_SVC_KV, 1u);
    s_kv_h = (s_kv && s_kv->open_self) ? s_kv->open_self() : S5_KV_INVALID_HANDLE;
    (void)S5_UI_REG_TR(s_ui, k_timelaps_tr);
    const S5UiHandle l1 = ui->add_l1_tab("tl.tab", TL_FOURCC);
    if (l1 < 0)
        return -5;
    s_settings_page = ui->add_l2_tab(l1, "tl.l2_rules");
    if (s_settings_page < 0)
        return -5;
    for (size_t i = 0; i < sizeof(s_items) / sizeof(s_items[0]); ++i) {
        if (ui->register_item(s_settings_page, &s_items[i]) < 0)
            return -5;
    }
    const S5UiHudSpec editor = {
        .plugin_fourcc = TL_FOURCC, .name = "Timelapse AE Editor",
        .on_render = render_editor, .on_key = editor_key,
    };
    s_editor_hud = ui->register_hud(&editor);
    if (s_editor_hud < 0)
        return -5;

    S5HookId ids[] = {S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID};
    if (hook->hook_bl(TL_STATE_CALL, (void *)on_interval_state, &ids[0],
                      (void **)&s_next_state) == S5_HOOK_OK &&
        hook->hook_bl(TL_RELEASE_CALL, (void *)on_interval_release, &ids[1],
                      (void **)&s_next_release) == S5_HOOK_OK &&
        hook->hook_bl(TL_RECORD_AE_CALL, (void *)record_ae, &ids[2],
                      (void **)&s_next_record_ae) == S5_HOOK_OK)
        return 0;

    /* Core rolls back UI registration. Retire partially installed hooks first
     * so in-flight calls can return before the failed plugin is reclaimed. */
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        if (ids[i] != S5_HOOK_INVALID_ID)
            (void)hook->hook_remove(ids[i]);
    }
    drain_hooks();
    return -4;
}

static void timelapse_on_config_ready(const S5PluginCtx *ctx)
{
    (void)ctx;
    __atomic_store_n(&s_enabled, 1u, __ATOMIC_RELEASE);
}

static const S5PluginDesc s_timelapse_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "timelaps",
    .on_register     = timelapse_on_register,
    .on_config_ready = timelapse_on_config_ready,
    .on_deinit       = timelapse_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void)
{
    return &s_timelapse_desc;
}
