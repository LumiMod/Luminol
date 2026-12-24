/* DC-S5 V2.90 long-exposure live view. */
#include <stddef.h>
#include <stdint.h>

#include "common/s5_common.h"
#include "common/s5_mem.h"
#include "generated/s5_redlines.h"
#include "s5_plugin_abi.h"

#define FOURCC_LGLV 0x564C474Cu /* LGLV */

static const S5TrEntry k_longlv_tr[] = {
    TRANSLATION("longlv.1s", S5_LANG_EN, "1 s"),
    TRANSLATION("longlv.1s", S5_LANG_ZH, "1秒"),
    TRANSLATION("longlv.af", S5_LANG_EN, "Compensate Simulated Gain"),
    TRANSLATION("longlv.af", S5_LANG_ZH, "补偿模拟增益"),
    TRANSLATION("longlv.auto_iso", S5_LANG_EN, "Auto ISO Boost (Min 100)"),
    TRANSLATION("longlv.auto_iso", S5_LANG_ZH, "自动ISO亮度补偿（下限100）"),
    TRANSLATION("longlv.eighth", S5_LANG_EN, "1/8 s"),
    TRANSLATION("longlv.eighth", S5_LANG_ZH, "1/8秒"),
    TRANSLATION("longlv.enable", S5_LANG_EN, "Long Exposure LV"),
    TRANSLATION("longlv.enable", S5_LANG_ZH, "长曝预览"),
    TRANSLATION("longlv.half", S5_LANG_EN, "1/2 s"),
    TRANSLATION("longlv.half", S5_LANG_ZH, "1/2秒"),
    TRANSLATION("longlv.off", S5_LANG_EN, "Off"),
    TRANSLATION("longlv.off", S5_LANG_ZH, "关闭"),
    TRANSLATION("longlv.on", S5_LANG_EN, "On"),
    TRANSLATION("longlv.on", S5_LANG_ZH, "开启"),
    TRANSLATION("longlv.page", S5_LANG_EN, "Live View"),
    TRANSLATION("longlv.page", S5_LANG_ZH, "取景"),
    TRANSLATION("longlv.q", S5_LANG_EN, "Q Menu Resize Boost"),
    TRANSLATION("longlv.q", S5_LANG_ZH, "Q菜单缩放加速"),
    TRANSLATION("longlv.quarter", S5_LANG_EN, "1/4 s"),
    TRANSLATION("longlv.quarter", S5_LANG_ZH, "1/4秒"),
    TRANSLATION("longlv.rate", S5_LANG_EN, "Preview Interval"),
    TRANSLATION("longlv.rate", S5_LANG_ZH, "取景速度"),
    TRANSLATION("longlv.tab", S5_LANG_EN, "Long Exposure Preview"),
    TRANSLATION("longlv.tab", S5_LANG_ZH, "长曝光预览"),
};


/* r2 is relative Sv and r3 is integration lines at this BL.
 * The stock caller publishes its original Tv/Sv after the call returns. */
#define LV_COMMIT_CALL  0x066F6414u /* BL 0x066F7BE6 */
#define TV_TO_LINES    0x066F4E7Eu
#define LV_TIMING      0x08B44218u
#define LV_STAGED_LINES 0x08B442FCu
#define AE_LV_PERIODS   0x08C9A7C6u /* copy of LV_PERIODS by 0x064A2A6A..0x064A2A6E */
#define SENSOR_FPS_CODE 0x08AB1708u /* 0x0A = 120 fps (flash.c) */
#define AF_EXPOSURE_CALC_CALL 0x065A05FCu /* BL to 0x0659FED2 */
#define AF_EXPOSURE_KIND 0x08B26258u /* Native meter field selection at 0x0659FFF0. */

#define UI_SHUTTER_TV  0x08CC1936u
#define USER_ISO       0x08CC4B6Au /* 0 = Auto ISO */
#define DRIVE_MODE     0x08CC1830u /* 0 = single */
#define RELEASE_ACTIVE 0x08AA0E42u
#define CAPTURE_STATE  0x08AAC2E4u /* 3 = live-view idle */
#define ARB_STATE      0x08AABA34u
#define ARB_PENDING    0x08AABA38u
#define ARB_CURRENT    0x08AABA3Cu
#define ARB_APPLYING   5u /* incoming mode's setup has run at 0x066644BC */
#define ARB_FINALIZE   8u /* pending mode activation at 0x06664DC2 */
/* Native release filters for S2 (0x0654461E) and S1 (0x0654468C). */
#define SHUTTER_FILTERS 0x08AA819Cu
#define SHUTTER_S1_FILTER 0x0100u
#define KEY_FULL_MASK  0x00000200u /* b0: S2 physical key packet */
#define FOCUS_RETURN_MS 1500u
#define AF_REFERENCE_ENTRY_MS 400u
#define UI_SCREEN      0x08A9288Cu /* 0x1001 = native live view */
#define SCREEN_TRANSITION 0x0001u
#define SCREEN_LIVE_VIEW 0x1001u
#define SCREEN_Q_MENU    0x70C4u
#define SCREEN_SETTINGS_FIRST 0x5020u
#define SCREEN_SETTINGS_LAST  0x50FFu
#define LV_DISPLAY_MODE 0x08AA0CA7u /* 2 = playback */
#define UI_RECORD_MODE  0x08AA1110u /* 1 = recording view */
#define UI_VIDEO_MODE  0x0B397588u
#define UI_MOVIE_REC   0x0B3939D8u
#define AE_MODE_OFFSET 0x1F0u
#define AE_PHOTO_M     0x12u

#define TV_ONE_SECOND     0
#define TV_STEP_PER_STOP 256
#define PREVIEW_RATE_COUNT 4u
#define TV_EIGHT_SECONDS (-3 * 256)
#define TV_SIXTY_SECONDS (-6 * 256) /* native nominal shutter code */
#define SV_MIN           (-256)
#define SV_MAX           (9 * 256) /* preview ceiling relative to ISO 100 */
#define SV_ISO_100       0
#define Q_SLOT1_ENABLED  0x08AB09EBu
#define Q_ALT_ENABLED    0x08AB09EFu
#define LV_GEOMETRY_0    0x09003CF8u
#define LV_LAYOUT_RECT   0x10u
#define LV_LAYOUT_REV    0x84u
#define LV_SMALL_FIT     0x09003F42u
#define Q_REPLAY_WINDOW_MS 600u
#define Q_REPLAY_FRAME_MS  1500u
#define Q_REPLAY_ON        0x80000000u
#define Q_CACHE_LOCKED     1u
#define Q_CACHE_POWER_OFF  2u
#define Q_CACHE_TIMER_MS   50u
#define LV_FMT_LINEAR_422  0x0830u
#define LV_FMT_TILED_422   0x88B0u

typedef void (*LvCommitFn)(void *ae, const void *params, int32_t sv, uint32_t lines);
typedef uint32_t (*TvToLinesFn)(int32_t tv, const volatile void *timing);

static const S5SysSvc *s_sys;
static const S5HookSvc *s_hook;
static const S5UiSvc *s_ui;
static const S5KeySvc *s_key;
static const S5SchedSvc *s_sched;
static LvCommitFn s_next_commit;
static int s_use_auto_iso_floor;
static int32_t s_preview_enabled;
static uint32_t s_preview_rate, s_ae_mode;
static uint32_t s_half_press_ms, s_half_release_tick, s_s1_monitor_mode;
static uint32_t s_full_key_down;
static int32_t s_af_reference_enabled;
static int32_t s_af_preview_bias;
static uint32_t s_af_preview_context, s_af_preview_lines;
static void (*s_next_af_exposure)(uint32_t context, int16_t *input, void *output,
                                  uint32_t *mode, uint8_t *changed, uint8_t *valid);
static uint32_t s_af_release_tick, s_af_monitor_mode;
static uint32_t s_idle_monitor_mode, s_settings_monitor_mode, s_settings_entry_tick;
static uint32_t s_q_tick;
static S5SchedHandle s_cache_timer = S5_SCHED_INVALID_HANDLE;

/* The 0x28-byte LCD descriptor plus an owned reference to its pixels. */
typedef struct {
    uint32_t source_wh, image[10], handle;
} LvCachedImage;

typedef struct {
    uint32_t xy, wh;
} LvRect;

typedef struct {
    uint32_t image[10], xy, reserved, wh, handle, flags;
} LvDisplayImage;

/* Native live-view image and resize request as built at 0x06819B04..0x06819B4C. */
typedef struct {
    uint16_t format, reserved;
    uint32_t plane_layout[10];
    uint32_t width, height;
    uint32_t end_fields[5];
} LvScaleImage;

typedef struct {
    LvScaleImage input, output;
    void *allocator;
    uint8_t allocate_output, transform, transform_mode, options;
} LvScaleRequest;

typedef struct {
    LvScaleImage image;
    uint32_t handle;
    uint32_t other_outputs[70];
} LvScaleResponse;

_Static_assert(sizeof(LvCachedImage) == 0x30u, "native cached frame");
_Static_assert(sizeof(LvDisplayImage) == 0x3Cu, "native display image");
_Static_assert(sizeof(LvScaleImage) == 0x48u && offsetof(LvScaleImage, width) == 0x2Cu,
               "native scale image");
_Static_assert(sizeof(LvScaleRequest) == 0x98u &&
               offsetof(LvScaleRequest, allocate_output) == 0x94u, "native scale request");
_Static_assert(sizeof(LvScaleResponse) == 0x164u &&
               offsetof(LvScaleResponse, handle) == 0x48u, "native scale response");

static uint32_t s_q_replay_available, s_q_replay_state, s_q_replay_lock;
static uint32_t s_q_request_press, s_q_request_mode, s_q_replay_press;
static uint32_t s_q_native_image_epoch;
static LvCachedImage s_q_cached_image;
static uint32_t s_q_cached_tick, s_q_cached_revision;
/* The replay lock also guards the resize scratch space. */
static LvScaleRequest s_q_scale_request;
static LvScaleResponse s_q_scale_response;

static uint8_t read8(uintptr_t addr) {
    return *(const volatile uint8_t *)addr;
}

static int still_monitor_idle(void) {
    return (read8(UI_VIDEO_MODE) & 4u) == 0u && read8(UI_MOVIE_REC) == 0u &&
           read8(DRIVE_MODE) == 0u && read8(RELEASE_ACTIVE) == 0u &&
           s5_mmio_rd32(CAPTURE_STATE) == 3u;
}

static int live_view_idle(void) {
    const uint32_t screen = s5_mmio_rd16(UI_SCREEN);
    return (screen == SCREEN_LIVE_VIEW || screen == SCREEN_Q_MENU) &&
           !__atomic_load_n(&s_full_key_down, __ATOMIC_ACQUIRE) &&
           s5_mmio_rd16(SHUTTER_FILTERS) == 0u && still_monitor_idle() &&
           s5_mmio_rd32(ARB_STATE) == 0u;
}

static int focus_return_active(uint32_t tick) {
    return tick == 0u || s_sys->tick_ms() - (tick - 1u) < FOCUS_RETURN_MS;
}

static uint32_t settings_monitor_mode(void) {
    const uint32_t mode = __atomic_load_n(&s_settings_monitor_mode, __ATOMIC_ACQUIRE);
    const uint32_t entry = __atomic_load_n(&s_settings_entry_tick, __ATOMIC_RELAXED);
    return mode != 0u && focus_return_active(entry) ? mode : 0u;
}

static int settings_view(uint32_t screen, int overlay_open) {
    return (screen >= SCREEN_SETTINGS_FIRST && screen <= SCREEN_SETTINGS_LAST) ||
           (screen == SCREEN_TRANSITION && (overlay_open || settings_monitor_mode() != 0u)) ||
           (screen == SCREEN_LIVE_VIEW && overlay_open);
}

/* Only substitute a long exposure request in a known still-preview context.
 * A separate short AF/AE request is rejected by plan_preview's timing match. */
static int allow_preview_commit(uint32_t screen, int settings) {
    if (__atomic_load_n(&s_full_key_down, __ATOMIC_ACQUIRE))
        return 0;
    const uint32_t shutter = s5_mmio_rd16(SHUTTER_FILTERS);
    const uint32_t arb = s5_mmio_rd32(ARB_STATE);
    if (settings) {
        if (shutter != 0u || !still_monitor_idle() ||
            read8(LV_DISPLAY_MODE) == 2u || read8(UI_RECORD_MODE) != 1u)
            return 0;
        const uint32_t mode = __atomic_load_n(&s_idle_monitor_mode, __ATOMIC_ACQUIRE);
        return mode != 0u && (arb == 0u ? s5_mmio_rd32(ARB_CURRENT) == mode :
                              (arb == ARB_APPLYING || arb == ARB_FINALIZE) &&
                              s5_mmio_rd32(ARB_PENDING) == mode);
    }
    if (!((screen == SCREEN_LIVE_VIEW && (shutter == 0u || shutter == SHUTTER_S1_FILTER)) ||
          (screen == SCREEN_Q_MENU && shutter == 0u)) || !still_monitor_idle())
        return 0;
    if (arb == 0u)
        return 1;
    if (screen != SCREEN_LIVE_VIEW || (arb != ARB_APPLYING && arb != ARB_FINALIZE))
        return 0;
    const uint32_t pending = s5_mmio_rd32(ARB_PENDING);
    if (pending == 0u)
        return 0;
    if (shutter == 0u &&
        ((pending == settings_monitor_mode() &&
          read8(LV_DISPLAY_MODE) != 2u && read8(UI_RECORD_MODE) == 1u) ||
         (pending == __atomic_load_n(&s_af_monitor_mode, __ATOMIC_ACQUIRE) &&
          focus_return_active(__atomic_load_n(&s_af_release_tick, __ATOMIC_ACQUIRE)))))
        return 1;
    /* The S1 release filter can still be set when the saved monitor mode
     * submits its normal exposure, in either setup or finalization. */
    return pending == __atomic_load_n(&s_s1_monitor_mode, __ATOMIC_ACQUIRE) &&
           focus_return_active(__atomic_load_n(&s_half_release_tick, __ATOMIC_ACQUIRE));
}

typedef int32_t (*NativeBufferFn)(uint32_t handle);

static int32_t retain_image(uint32_t handle) {
    return ((NativeBufferFn)0x06682459u)(handle);
}

static void release_image(uint32_t handle) {
    if (handle != 0u)
        (void)((NativeBufferFn)0x06682477u)(handle);
}

static int q_replay_enabled(void) {
    return (__atomic_load_n(&s_q_replay_state, __ATOMIC_ACQUIRE) & Q_REPLAY_ON) != 0u;
}

static int q_replay_active(void) {
    if (!q_replay_enabled() ||
        !__atomic_load_n(&s_preview_enabled, __ATOMIC_RELAXED) ||
        __atomic_load_n(&s_ae_mode, __ATOMIC_RELAXED) != AE_PHOTO_M ||
        !live_view_idle() || s5_mmio_rd32(SENSOR_FPS_CODE) == 0x0Au)
        return 0;
    const int32_t dial_tv = (int16_t)s5_mmio_rd16(UI_SHUTTER_TV);
    if (dial_tv >= TV_ONE_SECOND || dial_tv < TV_SIXTY_SECONDS)
        return 0;
    const uint32_t rate = __atomic_load_n(&s_preview_rate, __ATOMIC_RELAXED);
    /* Accept the rounded-up count or one less on the 60 Hz monitor timing. */
    const uint32_t periods = (60u + (1u << rate) - 1u) >> rate;
    return (uint32_t)(s5_mmio_rd16(AE_LV_PERIODS) - (periods - 1u)) <= 1u;
}

static void clear_cached_image(void) {
    release_image(s_q_cached_image.handle);
    s_q_cached_image.handle = 0u;
}

static int try_cache_lock(void) {
    uint32_t unlocked = 0u;
    return __atomic_compare_exchange_n(&s_q_replay_lock, &unlocked, Q_CACHE_LOCKED, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void cache_unlock(void) {
    uint32_t locked = Q_CACHE_LOCKED;
    if (__atomic_compare_exchange_n(&s_q_replay_lock, &locked, 0u, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        return;
    /* POWER_OFF set the flag while this callback owned the cache.
     * Release its native buffer reference before giving up ownership. */
    clear_cached_image();
    __atomic_store_n(&s_q_replay_lock, Q_CACHE_POWER_OFF, __ATOMIC_RELEASE);
}

static void disarm_q_replay(void) {
    __atomic_and_fetch(&s_q_replay_state, ~Q_REPLAY_ON, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_q_request_press, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_q_replay_press, 0u, __ATOMIC_RELAXED);
}

static void stop_q_replay(void) {
    disarm_q_replay();
    while (!try_cache_lock()) {
        if (__atomic_load_n(&s_q_replay_lock, __ATOMIC_ACQUIRE) & Q_CACHE_POWER_OFF)
            return;
        s_sys->yield_ms(1u);
    }
    while (__atomic_load_n(&s_q_replay_state, __ATOMIC_ACQUIRE) != 0u &&
           !(__atomic_load_n(&s_q_replay_lock, __ATOMIC_ACQUIRE) & Q_CACHE_POWER_OFF))
        s_sys->yield_ms(1u);
    clear_cached_image();
    cache_unlock();
}

static void power_off_q_replay(void) {
    disarm_q_replay();
    /* Core also releases native DRAM handles during POWER_OFF. Never sleep
     * waiting for a lock: if a callback owns it, that callback releases the
     * reference in cache_unlock(). No new callback can acquire this cache. */
    const uint32_t old = __atomic_fetch_or(&s_q_replay_lock, Q_CACHE_POWER_OFF, __ATOMIC_ACQ_REL);
    if (old == 0u)
        clear_cached_image();
}

static int32_t get_preview_rate(void *ctx) {
    (void)ctx;
    return (int32_t)__atomic_load_n(&s_preview_rate, __ATOMIC_RELAXED);
}

static void set_preview_rate(void *ctx, int32_t rate) {
    (void)ctx;
    if ((uint32_t)rate >= PREVIEW_RATE_COUNT || rate == get_preview_rate(NULL))
        return;
    const int replay_enabled = q_replay_enabled();
    if (replay_enabled)
        stop_q_replay();
    __atomic_store_n(&s_preview_rate, (uint32_t)rate, __ATOMIC_RELAXED);
    if (replay_enabled)
        __atomic_or_fetch(&s_q_replay_state, Q_REPLAY_ON, __ATOMIC_RELEASE);
}

static uint32_t half_shutter_monitor_mode(const S5KeyEvent *event) {
    if (event->screen_id != SCREEN_LIVE_VIEW || s_ui->is_open() ||
        ((event->b0_held | event->b0_trig) & KEY_FULL_MASK) != 0u ||
        __atomic_load_n(&s_full_key_down, __ATOMIC_ACQUIRE) || !still_monitor_idle() ||
        (s5_mmio_rd16(SHUTTER_FILTERS) & ~SHUTTER_S1_FILTER) != 0u)
        return 0u;

    /* A quick second press can arrive while the previous AF mode is still
     * active. Keep the identified monitor until that return window expires.
     * The commit must still target this exact mode and match stock LV timing. */
    const uint32_t release = __atomic_load_n(&s_half_release_tick, __ATOMIC_ACQUIRE);
    const uint32_t monitor = __atomic_load_n(&s_s1_monitor_mode, __ATOMIC_ACQUIRE);
    if (monitor != 0u && release != 0u && focus_return_active(release))
        return monitor;
    return s5_mmio_rd32(ARB_STATE) == 0u ? s5_mmio_rd32(ARB_CURRENT) : 0u;
}

static int observe_half_shutter(void *ctx, const S5KeyEvent *event) {
    (void)ctx;
    if (!__atomic_load_n(&s_preview_enabled, __ATOMIC_RELAXED))
        return 0;
    const uint32_t now = s_sys->tick_ms();
    if (event->ev_flags & S5_KEY_EV_PRESS) {
        const uint32_t monitor = half_shutter_monitor_mode(event);
        __atomic_store_n(&s_half_release_tick, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&s_half_press_ms, now, __ATOMIC_RELAXED);
        __atomic_store_n(&s_s1_monitor_mode, monitor, __ATOMIC_RELEASE);
    }
    if (event->ev_flags & S5_KEY_EV_RELEASE)
        __atomic_store_n(&s_half_release_tick, now + 1u, __ATOMIC_RELEASE);
    return 0;
}

static int observe_full_shutter(void *ctx, const S5KeyEvent *event) {
    (void)ctx;
    if (event->ev_flags & S5_KEY_EV_RELEASE) {
        __atomic_store_n(&s_full_key_down, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&s_full_key_down, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_s1_monitor_mode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_af_monitor_mode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_settings_monitor_mode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_settings_entry_tick, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_idle_monitor_mode, 0u, __ATOMIC_RELEASE);
    return 0;
}

static int observe_af_on(void *ctx, const S5KeyEvent *event) {
    (void)ctx;
    if (!__atomic_load_n(&s_preview_enabled, __ATOMIC_RELAXED))
        return 0;
    if (event->ev_flags & S5_KEY_EV_PRESS) {
        if (event->screen_id != SCREEN_LIVE_VIEW || s_ui->is_open())
            return 0;
        const uint32_t mode = __atomic_load_n(&s_idle_monitor_mode, __ATOMIC_ACQUIRE);
        const int idle = live_view_idle() && s5_mmio_rd32(ARB_CURRENT) == mode &&
                         ((event->b0_held | event->b0_trig) & KEY_FULL_MASK) == 0u;
        if (idle) {
            __atomic_store_n(&s_settings_monitor_mode, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&s_settings_entry_tick, 0u, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&s_af_release_tick, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&s_af_monitor_mode, idle ? mode : 0u, __ATOMIC_RELEASE);
    }
    if ((event->ev_flags & S5_KEY_EV_RELEASE) &&
        __atomic_load_n(&s_af_monitor_mode, __ATOMIC_ACQUIRE) != 0u)
        __atomic_store_n(&s_af_release_tick, s_sys->tick_ms() + 1u, __ATOMIC_RELEASE);
    return 0;
}

static int observe_settings_key(void *ctx, const S5KeyEvent *event) {
    (void)ctx;
    if (!__atomic_load_n(&s_preview_enabled, __ATOMIC_RELAXED) ||
        event->screen_id != SCREEN_LIVE_VIEW || s_ui->is_open() || !live_view_idle() ||
        ((event->b0_held | event->b0_trig) & KEY_FULL_MASK) != 0u)
        return 0;
    const uint32_t mode = __atomic_load_n(&s_idle_monitor_mode, __ATOMIC_ACQUIRE);
    if (mode != 0u && s5_mmio_rd32(ARB_CURRENT) == mode) {
        __atomic_store_n(&s_settings_entry_tick, s_sys->tick_ms() + 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&s_settings_monitor_mode, mode, __ATOMIC_RELEASE);
    }
    return 0;
}

static int observe_q(void *ctx, const S5KeyEvent *event) {
    (void)ctx;
    (void)event;
    __atomic_store_n(&s_q_tick, s_sys->tick_ms(), __ATOMIC_RELAXED);
    return 0;
}

static void (*s_next_q_enter)(uint32_t mode);
static void (*s_next_q_exit)(uint32_t mode);
static uint32_t (*s_next_q_layout_target)(void *display, const void *rect, uint32_t force);

static void request_q_replay(uint32_t mode) {
    if (!q_replay_active() || (mode != 0u && mode != 4u))
        return;
    const uint32_t press = __atomic_load_n(&s_q_tick, __ATOMIC_RELAXED);
    if (press == 0u || s_sys->tick_ms() - press >= Q_REPLAY_WINDOW_MS)
        return;
    __atomic_store_n(&s_q_request_mode, mode, __ATOMIC_RELAXED);
    __atomic_store_n(&s_q_request_press, press, __ATOMIC_RELEASE);
}

static void on_q_enter(uint32_t mode) {
    request_q_replay(mode);
    s_next_q_enter(mode);
}

static void on_q_exit(uint32_t mode) {
    request_q_replay(mode);
    s_next_q_exit(mode);
}

static uint32_t on_q_layout_target(void *display, const void *rect, uint32_t force) {
    const uintptr_t address = (uintptr_t)display;
    uint32_t press = __atomic_load_n(&s_q_request_press, __ATOMIC_ACQUIRE);
    if (address != LV_GEOMETRY_0 || press == 0u ||
        press != __atomic_load_n(&s_q_tick, __ATOMIC_RELAXED) ||
        s_sys->tick_ms() - press >= Q_REPLAY_WINDOW_MS)
        return s_next_q_layout_target(display, rect, force);

    const uint32_t before = s5_mmio_rd16(address + LV_LAYOUT_RECT + 4u);
    const uint32_t after = s5_mmio_rd16((uintptr_t)rect + 4u);
    const uint32_t mode = __atomic_load_n(&s_q_request_mode, __ATOMIC_RELAXED);
    /* The stock setter can invoke the resize callback before it returns. */
    if (before != 0u &&
        ((mode == 4u && after < before) || (mode == 0u && after > before)) &&
        __atomic_compare_exchange_n(&s_q_request_press, &press, 0u, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        __atomic_store_n(&s_q_replay_press, press, __ATOMIC_RELEASE);
    return s_next_q_layout_target(display, rect, force);
}

typedef void (*LcdFrameFn)(void *frame, void *display, const void *image, uint32_t flags,
                           uint32_t position, uint32_t source_wh, uint32_t output_index);
static LcdFrameFn s_next_q_lcd_direct, s_next_q_lcd_async;

static void remember_lcd_image(const void *image, uint32_t handle, uint32_t source_wh,
                               uint32_t revision) {
    const uint32_t actual_wh = s5_mmio_rd32((uintptr_t)image + 0x20u);
    if (!q_replay_active() || handle == 0u || (uint16_t)source_wh == 0u ||
        (source_wh >> 16) == 0u || (uint16_t)actual_wh == 0u ||
        (actual_wh >> 16) == 0u ||
        !try_cache_lock())
        return;
    if (q_replay_active() && revision == s5_mmio_rd32(LV_GEOMETRY_0 + LV_LAYOUT_REV) &&
        (s_q_cached_image.handle == handle || retain_image(handle) > 0)) {
        if (s_q_cached_image.handle != handle)
            clear_cached_image();
        s_q_cached_image.handle = handle;
        s_q_cached_image.source_wh = source_wh;
        for (size_t i = 0; i < sizeof(s_q_cached_image.image) / sizeof(uint32_t); ++i)
            s_q_cached_image.image[i] = s5_mmio_rd32((uintptr_t)image + 4u * i);
        s_q_cached_revision = revision;
        s_q_cached_tick = s_sys->tick_ms();
    }
    cache_unlock();
}

static int begin_lcd_handoff(const void *display) {
    if ((uintptr_t)display != LV_GEOMETRY_0)
        return 0;
    /* Count the handoff only while enabled so disabling can drain it. */
    uint32_t state = __atomic_load_n(&s_q_replay_state, __ATOMIC_RELAXED);
    do {
        if ((state & Q_REPLAY_ON) == 0u)
            return 0;
    } while (!__atomic_compare_exchange_n(&s_q_replay_state, &state, state + 1u, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    __atomic_add_fetch(&s_q_native_image_epoch, 1u, __ATOMIC_RELEASE);
    return 1;
}

static void on_q_lcd_direct(void *frame, void *display, const void *image, uint32_t handle,
                               uint32_t position, uint32_t source_wh, uint32_t output_index) {
    const int tracked = begin_lcd_handoff(display);
    const uint32_t revision = tracked ? s5_mmio_rd32(LV_GEOMETRY_0 + LV_LAYOUT_REV) : 0u;
    s_next_q_lcd_direct(frame, display, image, handle, position, source_wh, output_index);
    if (tracked) {
        if (output_index == 0u)
            remember_lcd_image(image, handle, source_wh, revision);
        __atomic_sub_fetch(&s_q_replay_state, 1u, __ATOMIC_RELEASE);
    }
}

static void on_q_lcd_async(void *frame, void *display, const void *image, uint32_t handle,
                              uint32_t position, uint32_t source_wh, uint32_t output_index) {
    const int tracked = begin_lcd_handoff(display);
    s_next_q_lcd_async(frame, display, image, handle, position, source_wh, output_index);
    if (tracked)
        __atomic_sub_fetch(&s_q_replay_state, 1u, __ATOMIC_RELEASE);
}

typedef void (*NativeObjectFn)(void *object);
typedef int32_t (*NativeDisplayBeginFn)(void *object);
typedef void (*NativeDisplayLayerFn)(void *object, uint32_t layer, const LvDisplayImage *image);
typedef void *(*NativeResizeEngineFn)(uint32_t kind);
typedef void (*NativeImageToScaleFn)(const uint32_t *image, LvScaleImage *native);
typedef void (*NativeScaleToImageFn)(uint32_t *image, const LvScaleImage *native);
typedef uint32_t (*NativeScaleDirectionFn)(const LvScaleRequest *request);
typedef int32_t (*NativeLvScaleFn)(uint32_t direction, const LvScaleRequest *request,
                                   LvScaleResponse *result, uint32_t flag);
typedef uint32_t (*NativeQSizeCheckFn)(void);
typedef uint32_t (*NativeGeometryFitFn)(void *display, uint32_t source_wh, void *rect);
typedef uint32_t (*NativeLcdNotifyFn)(void *display, const void *sizes, const void *options);

static uintptr_t native_method(const void *object, uint32_t offset) {
    const uintptr_t table = s5_mmio_rd32((uintptr_t)object);
    return table != 0u ? s5_mmio_rd32(table + offset) : 0u;
}

static int q_replay_current(uint32_t press, uint32_t revision, uint32_t epoch) {
    return q_replay_active() &&
           press == __atomic_load_n(&s_q_tick, __ATOMIC_RELAXED) &&
           revision == s5_mmio_rd32(LV_GEOMETRY_0 + LV_LAYOUT_REV) &&
           epoch == __atomic_load_n(&s_q_native_image_epoch, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&s_q_replay_state, __ATOMIC_ACQUIRE) == Q_REPLAY_ON;
}

/* Preserve the layout bit when reading a live frame. The still-image scaler
 * at 0x06547108 maps format 1 to 0x0830 regardless of the layout byte. */
static int32_t resize_live_image(uint32_t wh, LvDisplayImage *image) {
    LvScaleRequest *const request = &s_q_scale_request;
    LvScaleResponse *const response = &s_q_scale_response;
    s5_memzero(request, sizeof(*request));
    ((NativeImageToScaleFn)0x067FEC79u)(s_q_cached_image.image, &request->input);
    request->output.format = request->input.format & 0x7F7Fu;
    if ((request->input.format != LV_FMT_TILED_422 && request->input.format != LV_FMT_LINEAR_422) ||
        request->input.width == 0u || request->input.height == 0u)
        return -1;

    request->output.width = (uint16_t)wh;
    request->output.height = wh >> 16;
    request->allocator = ((NativeResizeEngineFn)0x06788DF7u)(6u);
    if (!request->allocator)
        return -2;
    request->allocate_output = 1u;
    s5_memzero(response, sizeof(*response));
    const uint32_t direction = ((NativeScaleDirectionFn)0x0681FC17u)(request);
    const int32_t result = ((NativeLvScaleFn)0x0681F811u)(direction, request, response, 1u);
    ((NativeObjectFn)native_method(request->allocator, 4u))(request->allocator);
    image->handle = response->handle;
    if (result != 0)
        return result;
    if (image->handle == 0u || response->image.format != request->output.format ||
        response->image.width != request->output.width ||
        response->image.height != request->output.height)
        return -3;
    ((NativeScaleToImageFn)0x067FEBFFu)(image->image, &response->image);
    image->wh = image->image[8];
    return image->wh == wh ? 0 : -3;
}

/* Present the scaled frame on the primary LCD layer using the native transaction. */
static void replay_q_image(void *display, uint32_t press) {
    const uintptr_t address = (uintptr_t)display;
    const uint32_t revision = s5_mmio_rd32(address + LV_LAYOUT_REV);
    const uint32_t epoch = __atomic_load_n(&s_q_native_image_epoch, __ATOMIC_ACQUIRE);
    if (!q_replay_current(press, revision, epoch) || s_q_cached_image.handle == 0u ||
        s_q_cached_revision + 1u != revision ||
        s_sys->tick_ms() - s_q_cached_tick > Q_REPLAY_FRAME_MS ||
        read8(LV_SMALL_FIT) != 0u || read8(Q_SLOT1_ENABLED) != 0u ||
        read8(Q_ALT_ENABLED) != 0u || ((NativeQSizeCheckFn)0x06751E41u)() != 0u)
        return;

    LvRect target = {0};
    if (((NativeGeometryFitFn)0x0679FA9Bu)(display, s_q_cached_image.source_wh, &target) != 0u ||
        (uint16_t)target.wh == 0u || (target.wh >> 16) == 0u)
        return;
    void *backend = (void *)s5_mmio_rd32(address + 8u);
    if (!backend)
        return;
    const uintptr_t begin = native_method(backend, 0x2Cu);
    const uintptr_t set_layer = native_method(backend, 0x34u);
    const uintptr_t commit = native_method(backend, 0x30u);
    if ((begin & set_layer & commit & 1u) == 0u)
        return;

    LvDisplayImage image;
    /* The native converter leaves optional descriptor fields untouched. */
    s5_memzero(&image, sizeof(image));
    image.xy = target.xy;
    const int32_t result = resize_live_image(target.wh, &image);
    if (result == 0 &&
        q_replay_current(press, revision, epoch) &&
        s5_mmio_rd32(address + 8u) == (uintptr_t)backend &&
        ((NativeDisplayBeginFn)begin)(backend) == 0) {
        const int current = q_replay_current(press, revision, epoch);
        if (current)
            ((NativeDisplayLayerFn)set_layer)(backend, 0u, &image);
        ((NativeObjectFn)commit)(backend);
        if (current && q_replay_current(press, revision, epoch)) {
            (void)((NativeLcdNotifyFn)0x0679FD37u)(display, &target, NULL);
            if (epoch == __atomic_load_n(&s_q_native_image_epoch, __ATOMIC_ACQUIRE) &&
                press == __atomic_load_n(&s_q_tick, __ATOMIC_RELAXED))
                s_q_cached_revision = s5_mmio_rd32(address + LV_LAYOUT_REV);
        }
    }
    release_image(image.handle);
}

static uint32_t (*s_next_q_resize)(void *display);

static uint32_t on_q_resize(void *display) {
    const uint32_t result = s_next_q_resize(display);
    if ((uintptr_t)display != LV_GEOMETRY_0 || !q_replay_enabled())
        return result;
    const uint32_t press = __atomic_exchange_n(&s_q_replay_press, 0u, __ATOMIC_ACQ_REL);
    if (press != 0u && s_sys->tick_ms() - press < Q_REPLAY_WINDOW_MS &&
        try_cache_lock()) {
        replay_q_image(display, press);
        cache_unlock();
    }
    return result;
}

static void maintain_q_cache(void *ctx, uint32_t now_ms) {
    (void)ctx;
    if (q_replay_enabled() && try_cache_lock()) {
        if (s_q_cached_image.handle != 0u &&
            (!q_replay_active() || now_ms - s_q_cached_tick > Q_REPLAY_FRAME_MS))
            clear_cached_image();
        cache_unlock();
    }
}

static int install_q_replay(void) {
    static const struct {
        uint32_t address, code;
    } dependencies[] = {
        {0x06682458u, 0x4604B510u}, /* retain image */
        {0x06682476u, 0x4604B510u}, /* release image */
        {0x06788DF6u, 0xB5102819u}, /* get scaler */
        {0x067FEC78u, 0x460BB570u}, /* convert an LCD descriptor to a live-view image */
        {0x067FEBFEu, 0xB08CB570u}, /* convert a live-view image to an LCD descriptor */
        {0x0681FC16u, 0x6AC16F42u}, /* select the native scale direction */
        {0x0681F810u, 0x4FFFE92Du}, /* live-view scale */
        {0x0660826Eu, 0xFDE7F149u}, /* BL to the native size check */
        {0x06751E40u, 0xF64F490Bu}, /* native size check */
        {0x0679FA9Au, 0x41F0E92Du}, /* fit a full-size live-view image */
        {0x06591F4Eu, 0xFEF2F20Du}, /* BL to the native LCD notification */
        {0x0679FD36u, 0x5FF0E92Du}, /* native LCD notification */
    };
    static const struct {
        uint32_t address, code;
        void *detour;
        void **next;
        int inline_hook;
    } hooks[] = {
        {0x068B5960u, 0xFF1AF5C5u, (void *)on_q_enter, (void **)&s_next_q_enter, 0},
        {0x068B6C60u, 0xFD9AF5C4u, (void *)on_q_exit, (void **)&s_next_q_exit, 0},
        {0x0679F712u, 0xFF99F7FFu, (void *)on_q_layout_target, (void **)&s_next_q_layout_target, 0},
        {0x06819F12u, 0xFDFBF577u, (void *)on_q_lcd_direct, (void **)&s_next_q_lcd_direct, 0},
        {0x0681981Eu, 0xF975F578u, (void *)on_q_lcd_async, (void **)&s_next_q_lcd_async, 0},
        {0x06608268u, 0x4FF1E92Du, (void *)on_q_resize, (void **)&s_next_q_resize, 1},
    };

    for (size_t i = 0; i < sizeof(dependencies) / sizeof(dependencies[0]); ++i) {
        const uint32_t a = dependencies[i].address;
        if (s5_mmio_rd16(a) != (uint16_t)dependencies[i].code ||
            s5_mmio_rd16(a + 2u) != (uint16_t)(dependencies[i].code >> 16))
            return 0;
    }
    S5HookId ids[sizeof(hooks) / sizeof(hooks[0])];
    const size_t count = sizeof(hooks) / sizeof(hooks[0]);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t addr = hooks[i].address;
        if (s5_addr_is_protected(addr, 4u) ||
            (hooks[i].code != 0u && (s5_mmio_rd16(addr) != (uint16_t)hooks[i].code ||
                                   s5_mmio_rd16(addr + 2u) != (uint16_t)(hooks[i].code >> 16))))
            return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        const int result = hooks[i].inline_hook
            ? s_hook->hook_inline(hooks[i].address, hooks[i].detour, &ids[i], hooks[i].next)
            : s_hook->hook_bl(hooks[i].address, hooks[i].detour, &ids[i], hooks[i].next);
        if (result != S5_HOOK_OK) {
            while (i != 0u)
                s_hook->hook_remove(ids[--i]);
            return 0;
        }
    }
    s_cache_timer = s_sched->add_timer(Q_CACHE_TIMER_MS, maintain_q_cache, NULL);
    if (s_cache_timer == S5_SCHED_INVALID_HANDLE) {
        for (size_t i = count; i != 0u; )
            (void)s_hook->hook_remove(ids[--i]);
        return 0;
    }
    return 1;
}

static uint32_t af_preview_context(int32_t dial_tv, uint32_t iso, uint32_t rate) {
    return ((uint32_t)(uint16_t)dial_tv << 16) | (iso << 8) | rate;
}

static int32_t af_reference_bias(uint32_t press, uint32_t now) {
    if (!__atomic_load_n(&s_preview_enabled, __ATOMIC_RELAXED) ||
        press == 0u || now - press >= AF_REFERENCE_ENTRY_MS ||
        __atomic_load_n(&s_half_release_tick, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&s_s1_monitor_mode, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&s_full_key_down, __ATOMIC_ACQUIRE) ||
        (s5_mmio_rd16(SHUTTER_FILTERS) & ~SHUTTER_S1_FILTER) != 0u ||
        s5_mmio_rd16(UI_SCREEN) != SCREEN_LIVE_VIEW ||
        s5_mmio_rd32(ARB_STATE) != 0u || !still_monitor_idle() || s_ui->is_open())
        return 0;

    const int32_t bias = __atomic_load_n(&s_af_preview_bias, __ATOMIC_ACQUIRE);
    if (bias <= 0)
        return 0;
    const uint32_t iso = read8(USER_ISO);
    const int32_t dial_tv = (int16_t)s5_mmio_rd16(UI_SHUTTER_TV);
    if (iso == 0u ||
        af_preview_context(dial_tv, iso, (uint32_t)get_preview_rate(NULL)) !=
            __atomic_load_n(&s_af_preview_context, __ATOMIC_RELAXED) ||
        s5_mmio_rd32(LV_STAGED_LINES) != __atomic_load_n(&s_af_preview_lines, __ATOMIC_RELAXED) ||
        bias != __atomic_load_n(&s_af_preview_bias, __ATOMIC_ACQUIRE))
        return 0;
    return bias;
}

static void apply_af_reference(uint32_t context, int16_t *input, void *output,
                               uint32_t *mode, uint8_t *changed, uint8_t *valid) {
    if (!__atomic_load_n(&s_af_reference_enabled, __ATOMIC_RELAXED) ||
        !__atomic_load_n(&s_af_preview_bias, __ATOMIC_ACQUIRE)) {
        s_next_af_exposure(context, input, output, mode, changed, valid);
        return;
    }

    const uint32_t press = __atomic_load_n(&s_half_press_ms, __ATOMIC_ACQUIRE);
    const int32_t bias = af_reference_bias(press, s_sys->tick_ms());
    const uint32_t kind = s5_mmio_rd32(AF_EXPOSURE_KIND);
    /* Kind 2 uses a fixed reference and does not read the copied fields. */
    if (!bias || kind == 2u) {
        s_next_af_exposure(context, input, output, mode, changed, valid);
        return;
    }

    const uint32_t field = kind == 3u ? 1u : (kind == 5u || kind == 6u ? 2u : 0u);
    const int32_t meter = input[field];
    /* 0x065A0708 copies these fields to the caller's stack. Use the adjusted
     * reference for both the native mode choice and its Tv/Sv calculation. */
    if (meter > INT16_MIN + bias && meter < INT16_MAX)
        input[field] = (int16_t)(meter - bias);
    s_next_af_exposure(context, input, output, mode, changed, valid);
    input[field] = (int16_t)meter;
}

static int install_af_reference(void) {
    S5HookId id;
    if (s5_mmio_rd16(AF_EXPOSURE_CALC_CALL) == 0xF7FFu &&
        s5_mmio_rd16(AF_EXPOSURE_CALC_CALL + 2u) == 0xFC69u &&
        s5_mmio_rd16(0x0659FED2u) == 0xE92Du &&
        s5_mmio_rd16(0x0659FED4u) == 0x4FFFu &&
        s5_mmio_rd16(0x065A0700u) == 0x220Eu && /* 14-byte private input copy */
        s5_mmio_rd16(0x065A0722u) == 0xA901u && /* r1 points to the copy */
        s5_mmio_rd16(0x065A0724u) == 0xF7FFu &&
        s5_mmio_rd16(0x065A0726u) == 0xFEDFu &&
        s5_mmio_rd32(0x064A1510u) + 0x5ACu == AF_EXPOSURE_KIND)
        return s_hook->hook_bl(AF_EXPOSURE_CALC_CALL, (void *)apply_af_reference, &id,
                            (void **)&s_next_af_exposure) == S5_HOOK_OK;
    return 0;
}

static int plan_preview(int32_t sv, uint32_t lines, int32_t dial_tv, int32_t target_tv,
                        int auto_iso, int32_t *preview_sv, uint32_t *preview_lines) {
    if (dial_tv >= TV_ONE_SECOND || dial_tv < TV_SIXTY_SECONDS ||
        sv < SV_MIN || sv > SV_MAX)
        return 0;

    const TvToLinesFn convert = (TvToLinesFn)(uintptr_t)(TV_TO_LINES | 1u);
    const volatile void *timing = (const volatile void *)(uintptr_t)LV_TIMING;
    /* A mode transition can leave the native conversion clock empty. */
    if (lines == 0u || s5_mmio_rd16(LV_TIMING) == 0u ||
        s5_mmio_rd16(LV_TIMING + 4u) == 0u || s5_mmio_rd32(LV_TIMING + 32u) == 0u)
        return 0;

    /* Match the shutter-effect request before changing either argument. */
    const int32_t stock_tv = dial_tv < TV_EIGHT_SECONDS ? TV_EIGHT_SECONDS : dial_tv;
    if (lines != convert(stock_tv, timing))
        return 0;
    const uint32_t shorter_lines = convert(target_tv, timing);
    if (shorter_lines == 0u || shorter_lines >= lines)
        return 0;

    const int32_t reference_tv = auto_iso ? stock_tv : dial_tv;
    int32_t desired_sv = sv + target_tv - reference_tv;
    /* Model an ISO 100 Auto ISO minimum beyond the native monitor cap. */
    const int32_t floor_sv = SV_ISO_100 + target_tv - dial_tv;
    if (auto_iso && __atomic_load_n(&s_use_auto_iso_floor, __ATOMIC_RELAXED) &&
        dial_tv < stock_tv && desired_sv < floor_sv)
        desired_sv = floor_sv;
    *preview_sv = desired_sv > SV_MAX ? SV_MAX : desired_sv;
    *preview_lines = shorter_lines;
    return 1;
}

static void commit_live_view(void *ae, const void *params, int32_t sv, uint32_t lines) {
    const uint32_t native_lines = lines;
    const int32_t native_sv = sv;
    int32_t bias = 0;
    uint32_t bias_context = 0u;
    const uint32_t ae_mode = ae ? read8((uintptr_t)ae + AE_MODE_OFFSET) : 0u;
    __atomic_store_n(&s_ae_mode, ae_mode, __ATOMIC_RELAXED);
    if (ae_mode == AE_PHOTO_M && __atomic_load_n(&s_preview_enabled, __ATOMIC_RELAXED)) {
        const uint32_t rate = __atomic_load_n(&s_preview_rate, __ATOMIC_RELAXED);
        const int32_t target_tv = TV_ONE_SECOND + (int32_t)rate * TV_STEP_PER_STOP;
        const int32_t dial_tv = (int16_t)s5_mmio_rd16(UI_SHUTTER_TV);
        const uint32_t iso = read8(USER_ISO);
        const uint32_t screen = s5_mmio_rd16(UI_SCREEN);
        const int overlay_open = s_ui->is_open();
        const int settings = settings_view(screen, overlay_open);
        int32_t new_sv;
        uint32_t new_lines;
        if ((!overlay_open || settings) && allow_preview_commit(screen, settings) &&
            plan_preview(sv, lines, dial_tv, target_tv, iso == 0u, &new_sv, &new_lines) &&
            __atomic_load_n(&s_preview_enabled, __ATOMIC_RELAXED) &&
            __atomic_load_n(&s_preview_rate, __ATOMIC_RELAXED) == rate &&
            s5_mmio_rd16(UI_SCREEN) == screen && s_ui->is_open() == overlay_open &&
            allow_preview_commit(screen, settings)) {
            sv = new_sv;
            lines = new_lines;
            if (screen == SCREEN_LIVE_VIEW && !overlay_open && iso != 0u &&
                dial_tv < TV_EIGHT_SECONDS &&
                __atomic_load_n(&s_af_reference_enabled, __ATOMIC_RELAXED)) {
                bias = sv - (native_sv + target_tv - TV_EIGHT_SECONDS);
                bias_context = af_preview_context(dial_tv, iso, rate);
            }
            if (settings) {
                __atomic_store_n(&s_settings_entry_tick, 0u, __ATOMIC_RELAXED);
                __atomic_store_n(&s_settings_monitor_mode,
                                 __atomic_load_n(&s_idle_monitor_mode, __ATOMIC_ACQUIRE),
                                 __ATOMIC_RELEASE);
            } else if (screen == SCREEN_LIVE_VIEW && live_view_idle()) {
                __atomic_store_n(&s_idle_monitor_mode, s5_mmio_rd32(ARB_CURRENT), __ATOMIC_RELEASE);
                const uint32_t entry = __atomic_load_n(&s_settings_entry_tick, __ATOMIC_RELAXED);
                if (entry == 0u || !focus_return_active(entry))
                    __atomic_store_n(&s_settings_monitor_mode, 0u, __ATOMIC_RELEASE);
            }
        }
    }
    __atomic_store_n(&s_af_preview_bias, 0, __ATOMIC_RELEASE);
    s_next_commit(ae, params, sv, lines);
    if (bias > 0) {
        const uint32_t staged = s5_mmio_rd32(LV_STAGED_LINES);
        if (staged != 0u && staged < native_lines) {
            __atomic_store_n(&s_af_preview_context, bias_context, __ATOMIC_RELAXED);
            __atomic_store_n(&s_af_preview_lines, staged, __ATOMIC_RELAXED);
            __atomic_store_n(&s_af_preview_bias, bias, __ATOMIC_RELEASE);
        }
    }
}

static int32_t get_preview(void *ctx) {
    (void)ctx;
    return __atomic_load_n(&s_preview_enabled, __ATOMIC_RELAXED);
}

static void set_preview(void *ctx, int32_t value) {
    (void)ctx;
    const int32_t enabled = value != 0;
    if (enabled == get_preview(NULL))
        return;
    __atomic_store_n(&s_half_release_tick, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_half_press_ms, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_af_preview_bias, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_s1_monitor_mode, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_af_release_tick, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_af_monitor_mode, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_idle_monitor_mode, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_settings_monitor_mode, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_settings_entry_tick, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_preview_enabled, enabled, __ATOMIC_RELAXED);
}

static void on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    set_preview(NULL, 0);
    __atomic_store_n(&s_use_auto_iso_floor, 0, __ATOMIC_RELAXED);
    if (s_q_replay_available) {
        if (reason == S5_DEINIT_POWER_OFF)
            power_off_q_replay();
        else
            stop_q_replay();
    }
}

static int32_t get_q_replay(void *ctx) {
    (void)ctx;
    return q_replay_enabled();
}

static void set_q_replay(void *ctx, int32_t value) {
    (void)ctx;
    if (value == get_q_replay(NULL))
        return;
    if (!value)
        stop_q_replay();
    else if (s_q_replay_available)
        __atomic_or_fetch(&s_q_replay_state, Q_REPLAY_ON, __ATOMIC_RELEASE);
}

static int32_t get_auto_iso_brightness(void *ctx) {
    (void)ctx;
    return __atomic_load_n(&s_use_auto_iso_floor, __ATOMIC_RELAXED);
}

static void set_auto_iso_brightness(void *ctx, int32_t value) {
    (void)ctx;
    __atomic_store_n(&s_use_auto_iso_floor, value != 0, __ATOMIC_RELAXED);
}

/* DevKit resets enum items to index zero. Put the default "on" first. */
static int32_t get_af_reference_choice(void *ctx) {
    (void)ctx;
    return !__atomic_load_n(&s_af_reference_enabled, __ATOMIC_RELAXED);
}

static void set_af_reference_choice(void *ctx, int32_t value) {
    (void)ctx;
    if ((uint32_t)value <= 1u && s_next_af_exposure)
        __atomic_store_n(&s_af_reference_enabled, value == 0, __ATOMIC_RELAXED);
}

static int longlv_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui = (const S5UiSvc *)ctx->query_service(S5_SVC_UI, 2u);
    s_key = (const S5KeySvc *)ctx->query_service(S5_SVC_KEY, 1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);
    if (!s_sys || !s_sys->yield_ms || !s_sys->tick_ms ||
        !s_hook || !s_hook->hook_bl || !s_hook->hook_inline || !s_hook->hook_remove ||
        !s_ui || !s_ui->is_open || !s_key || !s_key->register_hook ||
        !s_sched || !s_sched->add_timer)
        return -1;
    if (S5_UI_REG_TR(s_ui, k_longlv_tr) != 0)
        return -3;
    if (s5_addr_is_protected(LV_COMMIT_CALL, 4u) ||
        s5_mmio_rd16(LV_COMMIT_CALL) != 0xF001u ||
        s5_mmio_rd16(LV_COMMIT_CALL + 2u) != 0xFBE7u ||
        s5_mmio_rd16(TV_TO_LINES) != 0xB570u ||
        s5_mmio_rd16(TV_TO_LINES + 2u) != 0x460Cu)
        return -2;

    S5HookId id;
    if (s_hook->hook_bl(LV_COMMIT_CALL, (void *)commit_live_view, &id,
                     (void **)&s_next_commit) != S5_HOOK_OK)
        return -4;
    static const S5KeyHookSpec half_shutter_key = {
        .plugin_fourcc = FOURCC_LGLV, .key_id = S5_KEY_ID_SHUTTER_HALF,
        .scope_mask = S5_KEY_SCOPE_ALL, .ev_mask = S5_KEY_EV_PRESS | S5_KEY_EV_RELEASE,
        .on_key = observe_half_shutter,
    };
    static const S5KeyHookSpec full_shutter_key = {
        .plugin_fourcc = FOURCC_LGLV, .key_id = S5_KEY_ID_SHUTTER_FULL,
        .scope_mask = S5_KEY_SCOPE_ALL, .ev_mask = S5_KEY_EV_PRESS | S5_KEY_EV_RELEASE,
        .on_key = observe_full_shutter,
    };
    static const S5KeyHookSpec af_on_key = {
        .plugin_fourcc = FOURCC_LGLV, .key_id = S5_KEY_ID_AF_ON,
        .scope_mask = S5_KEY_SCOPE_ALL, .ev_mask = S5_KEY_EV_PRESS | S5_KEY_EV_RELEASE,
        .on_key = observe_af_on,
    };
    static const S5KeyHookSpec settings_key = {
        .plugin_fourcc = FOURCC_LGLV, .key_id = S5_KEY_ID_CENTER,
        .scope_mask = S5_KEY_SCOPE_ALL, .ev_mask = S5_KEY_EV_PRESS,
        .on_key = observe_settings_key,
    };
    if (s_key->register_hook(&half_shutter_key) < 0 || s_key->register_hook(&full_shutter_key) < 0 ||
        s_key->register_hook(&af_on_key) < 0 || s_key->register_hook(&settings_key) < 0)
        return -8;
    static const S5KeyHookSpec q_key = {
        .plugin_fourcc = FOURCC_LGLV, .key_id = S5_KEY_ID_Q_MENU,
        .scope_mask = S5_KEY_SCOPE_ALL, .ev_mask = S5_KEY_EV_PRESS,
        .on_key = observe_q,
    };
    if (s_key->register_hook(&q_key) >= 0)
        s_q_replay_available = (uint32_t)install_q_replay();

    const int af_available = install_af_reference();
    if (af_available)
        set_af_reference_choice(NULL, 0);

    const S5UiHandle tab = s_ui->add_l1_tab("longlv.tab", FOURCC_LGLV);
    if (tab < 0)
        return -5;
    const S5UiHandle settings = s_ui->add_l2_tab(tab, "longlv.page");
    if (settings < 0)
        return -6;
    static const char *const rates[] = {"longlv.1s", "longlv.half", "longlv.quarter", "longlv.eighth"};
    static const char *const af_choices[] = {"longlv.on", "longlv.off"};
    _Static_assert(sizeof(rates) / sizeof(rates[0]) == PREVIEW_RATE_COUNT, "Preview speed labels");
    static const S5UiItemSpec preview_item = {
        .plugin_fourcc = FOURCC_LGLV, .item_id = 1u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "longlv.enable", .get_val = get_preview, .set_val = set_preview,
    };
    static const S5UiItemSpec rate_item = {
        .plugin_fourcc = FOURCC_LGLV, .item_id = 10u, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "longlv.rate", .get_val = get_preview_rate, .set_val = set_preview_rate,
        .enum_labels = rates, .enum_count = PREVIEW_RATE_COUNT,
    };
    static S5UiItemSpec af_item = {
        .plugin_fourcc = FOURCC_LGLV, .item_id = 12u, .kind = S5_UI_ENUM,
        .label = "longlv.af", .get_val = get_af_reference_choice,
        .set_val = set_af_reference_choice, .enum_labels = af_choices, .enum_count = 2u,
    };
    static S5UiItemSpec replay_item = {
        .plugin_fourcc = FOURCC_LGLV, .item_id = 8u, .kind = S5_UI_TOGGLE,
        .label = "longlv.q", .get_val = get_q_replay, .set_val = set_q_replay,
    };
    static const S5UiItemSpec brightness_item = {
        .plugin_fourcc = FOURCC_LGLV, .item_id = 9u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST,
        .label = "longlv.auto_iso",
        .get_val = get_auto_iso_brightness, .set_val = set_auto_iso_brightness,
    };
    af_item.flags = af_available ? S5_UI_FLAG_PERSIST : S5_UI_FLAG_DISABLED;
    replay_item.flags = s_q_replay_available ? S5_UI_FLAG_PERSIST : S5_UI_FLAG_DISABLED;
    if (s_ui->register_item(settings, &preview_item) < 0 ||
        s_ui->register_item(settings, &rate_item) < 0 ||
        s_ui->register_item(settings, &af_item) < 0 ||
        s_ui->register_item(settings, &replay_item) < 0 ||
        s_ui->register_item(settings, &brightness_item) < 0)
        return -7;
    return 0;
}

static const S5PluginDesc k_longlv_desc = {
    .magic = S5_PLUGIN_DESC_MAGIC,
    .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "longlv",
    .flags = S5_PLG_FLAG_NONE,
    .on_register = longlv_on_register,
    .on_config_ready = NULL,
    .on_deinit = on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &k_longlv_desc;
}
