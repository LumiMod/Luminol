#ifndef S5_TL_EXPOSURE_H
#define S5_TL_EXPOSURE_H

#include "s5_tl_ae.h"

#define S5_TL_ISO_MIN_STEP      0   /* ISO 100 */
#define S5_TL_ISO_MAX_STEP      27  /* ISO 51200 */
#define S5_TL_SHUTTER_MIN_STEP (-42) /* 1/16000 s */
#define S5_TL_SHUTTER_MAX_STEP   18  /* 60 s */

/* DC-S5 exposure values use 256 units per stop. Relative Sv is zero at ISO 100.
 * Tv increases toward shorter exposures, so its sign is reversed for the planner.
 * The native tables round their positive and negative fractions differently.
 */
static inline int16_t s5_tl_native_sv(int16_t step)
{
    return (int16_t)((step * 256 + 1) / 3);
}

static inline int16_t s5_tl_native_tv(int16_t step)
{
    return (int16_t)(step > 0 ? -(step * 256 / 3) : (-step * 256 + 2) / 3);
}

static inline int16_t s5_tl_from_native_ev(int32_t ev)
{
    const int32_t rounded = ev * 3 + (ev < 0 ? -128 : 128);
    return (int16_t)(rounded / 256);
}

/* Conservative upper bound in milliseconds for the steps from 1/2 s to 60 s.
 * Round APEX durations upward, including nominal values such as 30 s (32 s).
 */
static const uint32_t s5_tl_shutter_ms[] = {
    500, 630, 794, 1000, 1300, 1600, 2000, 2520, 3200, 4000, 5040,
    6350, 8000, 10080, 13000, 16000, 20159, 25399, 32000, 40318, 50797, 64000,
};

/* Fixed-interval shooting has to finish exposure before the next release.
 * Leave at least one shorter shutter setting when exposure would fill the period.
 * Sensor readout, autofocus and card writes can still delay a frame.
 */
static inline int16_t s5_tl_interval_shutter_max(uint32_t interval_ms)
{
    int16_t step = S5_TL_SHUTTER_MAX_STEP;
    while (step >= -3 && s5_tl_shutter_ms[step + 3] >= interval_ms)
        --step;
    return step;
}

/* Match the native range on the exact 1/3-EV grid, with the interval cap.
 * Collapse a user range entirely outside it to the nearest available limit. */
static inline bool s5_tl_native_limits(S5TlAeConfig *config, int16_t iso_base,
                                       int16_t sv_min, int16_t sv_max,
                                       int16_t tv_min, int16_t tv_max,
                                       uint32_t interval_ms)
{
    if (config->iso.min > config->iso.max || config->shutter.min > config->shutter.max ||
        sv_min > sv_max || tv_min > tv_max)
        return false;

    S5TlAeRange iso = {S5_TL_ISO_MIN_STEP, S5_TL_ISO_MAX_STEP};
    S5TlAeRange shutter = {
        S5_TL_SHUTTER_MIN_STEP,
        interval_ms == 0 ? S5_TL_SHUTTER_MAX_STEP : s5_tl_interval_shutter_max(interval_ms),
    };
    while (iso.min <= iso.max && s5_tl_native_sv(iso.min) + iso_base < sv_min)
        ++iso.min;
    while (iso.min <= iso.max && s5_tl_native_sv(iso.max) + iso_base > sv_max)
        --iso.max;
    while (shutter.min <= shutter.max && s5_tl_native_tv(shutter.min) > tv_max)
        ++shutter.min;
    while (shutter.min <= shutter.max && s5_tl_native_tv(shutter.max) < tv_min)
        --shutter.max;
    if (iso.min > iso.max || shutter.min > shutter.max)
        return false;

    config->iso.min = s5_tl_ae_clamp(config->iso.min, iso);
    config->iso.max = s5_tl_ae_clamp(config->iso.max, iso);
    config->shutter.min = s5_tl_ae_clamp(config->shutter.min, shutter);
    config->shutter.max = s5_tl_ae_clamp(config->shutter.max, shutter);
    return true;
}

#endif
