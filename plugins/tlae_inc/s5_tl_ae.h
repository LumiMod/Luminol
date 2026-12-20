#ifndef S5_TL_AE_H
#define S5_TL_AE_H

#include <stdbool.h>
#include <stdint.h>

/* Fixed aperture. Values increase with ISO or with a longer shutter time.
 * Both settings and their metered exposure sum are measured in 1/3 EV steps.
 * The shooting adapter supplies native and interval-limited ranges in these units.
 */
typedef enum {
    S5_TL_AE_ISO_FIRST,
    S5_TL_AE_SHUTTER_FIRST,
} S5TlAePriority;

typedef struct {
    int16_t min;
    int16_t max;
} S5TlAeRange;

typedef struct {
    S5TlAePriority priority;
    S5TlAeRange iso;
    S5TlAeRange shutter;
    uint16_t switch_error;  /* Minimum remaining exposure error in 1/3 EV steps. */
    uint16_t switch_frames; /* Consecutive eligible frames. Use 1 for immediate switching. */
} S5TlAeConfig;

typedef struct {
    int16_t iso;
    int16_t shutter;
} S5TlAeExposure;

typedef struct {
    S5TlAeConfig config;
    int16_t secondary_start;
    int32_t switch_count; /* Signed by exposure direction. Stays at the limit once switched. */
} S5TlAeSequence;

typedef struct {
    S5TlAeExposure exposure;
    int32_t remaining_error;
} S5TlAePlan;

static inline int16_t s5_tl_ae_clamp(int32_t value, S5TlAeRange range)
{
    if (value < range.min)
        return range.min;
    if (value > range.max)
        return range.max;
    return (int16_t)value;
}

/* Start a new time-lapse or restart after a change of exposure constraints. */
static inline bool s5_tl_ae_start(S5TlAeSequence *sequence, S5TlAeConfig config,
                                 S5TlAeExposure initial)
{
    if ((config.priority != S5_TL_AE_ISO_FIRST && config.priority != S5_TL_AE_SHUTTER_FIRST) ||
        config.iso.min > config.iso.max || config.shutter.min > config.shutter.max ||
        config.switch_frames == 0)
        return false;

    sequence->config = config;
    sequence->secondary_start = config.priority == S5_TL_AE_ISO_FIRST
        ? s5_tl_ae_clamp(initial.shutter, config.shutter)
        : s5_tl_ae_clamp(initial.iso, config.iso);
    sequence->switch_count = 0;
    return true;
}

/* A missed meter reading breaks the consecutive count, but keeps an active switch. */
static inline void s5_tl_ae_metering_gap(S5TlAeSequence *sequence)
{
    const int32_t switch_frames = sequence->config.switch_frames;
    if (sequence->switch_count > -switch_frames && sequence->switch_count < switch_frames)
        sequence->switch_count = 0;
}

/* Call once for each frame with a valid meter reading, after a successful start.
 * The target is the total ISO + shutter contribution needed at the fixed aperture.
 * Use a copy of the sequence if the settings can be rejected before capture.
 */
static inline S5TlAePlan s5_tl_ae_plan(S5TlAeSequence *sequence, int16_t target)
{
    const S5TlAeConfig *config = &sequence->config;
    const bool iso_first = config->priority == S5_TL_AE_ISO_FIRST;
    const S5TlAeRange primary_range = iso_first ? config->iso : config->shutter;
    const S5TlAeRange secondary_range = iso_first ? config->shutter : config->iso;
    const int32_t secondary_start = sequence->secondary_start;
    const int16_t primary = s5_tl_ae_clamp(target - secondary_start, primary_range);
    const int16_t secondary_target = s5_tl_ae_clamp(target - primary, secondary_range);
    const int32_t direction = (secondary_target > secondary_start) -
                              (secondary_target < secondary_start);
    const int32_t switch_at = direction * config->switch_frames;

    /* Once the secondary setting is active, unwind it as the light returns.
     * Re-arm the gate when the primary setting can handle the exposure again.
     */
    if (direction == 0) {
        sequence->switch_count = 0;
    } else if (sequence->switch_count != switch_at) {
        const int32_t error = (target - primary - secondary_start) * direction;
        if (error < config->switch_error) {
            sequence->switch_count = 0;
        } else {
            if (sequence->switch_count * direction < 0)
                sequence->switch_count = 0;
            sequence->switch_count += direction;
        }
    }

    const int16_t secondary = sequence->switch_count == switch_at
        ? secondary_target : sequence->secondary_start;
    const S5TlAePlan plan = {
        .exposure = { .iso = iso_first ? primary : secondary,
                      .shutter = iso_first ? secondary : primary },
        .remaining_error = target - primary - secondary,
    };
    return plan;
}

#endif
