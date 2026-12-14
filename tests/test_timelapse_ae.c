#include <assert.h>
#include <stdio.h>
#include "../plugins/tlae_inc/s5_tl_exposure.h"

static const S5TlAeConfig iso_first = {
    .priority = S5_TL_AE_ISO_FIRST,
    .iso = { .min = -3, .max = 6 },
    .shutter = { .min = -6, .max = 6 },
    .switch_frames = 1,
};

static void expect_frame(S5TlAeSequence *sequence, int16_t target,
                         int16_t iso, int16_t shutter, int32_t error)
{
    S5TlAePlan plan = s5_tl_ae_plan(sequence, target);
    assert(plan.exposure.iso == iso);
    assert(plan.exposure.shutter == shutter);
    assert(plan.remaining_error == error);
}

static void test_iso_first(void)
{
    S5TlAeSequence sequence;
    assert(s5_tl_ae_start(&sequence, iso_first, (S5TlAeExposure){0, 0}));

    expect_frame(&sequence, 3, 3, 0, 0);
    expect_frame(&sequence, 6, 6, 0, 0);
    expect_frame(&sequence, 8, 6, 2, 0);
    expect_frame(&sequence, 30, 6, 6, 18);
    expect_frame(&sequence, 7, 6, 1, 0);
    expect_frame(&sequence, 5, 5, 0, 0);
    expect_frame(&sequence, -10, -3, -6, -1);
    expect_frame(&sequence, -3, -3, 0, 0);
}

static void test_shutter_first(void)
{
    S5TlAeSequence sequence;
    S5TlAeConfig config = iso_first;
    config.priority = S5_TL_AE_SHUTTER_FIRST;
    assert(s5_tl_ae_start(&sequence, config, (S5TlAeExposure){3, -2}));

    expect_frame(&sequence, 4, 3, 1, 0);
    expect_frame(&sequence, 9, 3, 6, 0);
    expect_frame(&sequence, 11, 5, 6, 0);
    expect_frame(&sequence, 8, 3, 5, 0);
    expect_frame(&sequence, -8, -2, -6, 0);
}

static void test_delayed_switch(void)
{
    S5TlAeSequence sequence;
    S5TlAeConfig config = iso_first;
    config.switch_error = 2;
    config.switch_frames = 3;
    assert(s5_tl_ae_start(&sequence, config, (S5TlAeExposure){0, 0}));

    expect_frame(&sequence, 8, 6, 0, 2);
    expect_frame(&sequence, 8, 6, 0, 2);
    expect_frame(&sequence, 7, 6, 0, 1); /* Below threshold resets the count. */
    expect_frame(&sequence, 8, 6, 0, 2);
    expect_frame(&sequence, 8, 6, 0, 2);
    expect_frame(&sequence, 8, 6, 2, 0);
    expect_frame(&sequence, 7, 6, 1, 0); /* Keep unwinding below threshold. */
    expect_frame(&sequence, 6, 6, 0, 0);
    expect_frame(&sequence, 8, 6, 0, 2);
    expect_frame(&sequence, 8, 6, 0, 2);
    expect_frame(&sequence, -5, -3, 0, -2); /* Opposite direction starts a new count. */
    expect_frame(&sequence, -5, -3, 0, -2);
    expect_frame(&sequence, -5, -3, -2, 0);
    expect_frame(&sequence, -4, -3, -1, 0);

    assert(s5_tl_ae_start(&sequence, config, (S5TlAeExposure){0, 0}));
    expect_frame(&sequence, -5, -3, 0, -2);
}

static void test_metering_gap(void)
{
    S5TlAeSequence sequence;
    S5TlAeConfig config = iso_first;
    config.switch_frames = 2;
    assert(s5_tl_ae_start(&sequence, config, (S5TlAeExposure){0, 0}));

    expect_frame(&sequence, 9, 6, 0, 3);
    s5_tl_ae_metering_gap(&sequence);
    expect_frame(&sequence, 9, 6, 0, 3);
    expect_frame(&sequence, 9, 6, 3, 0);
    s5_tl_ae_metering_gap(&sequence);
    expect_frame(&sequence, 8, 6, 2, 0);
}

static void test_limits(void)
{
    S5TlAeSequence sequence;
    S5TlAeConfig config = iso_first;
    const S5TlAeExposure initial = {0, 10};

    config.shutter = (S5TlAeRange){6, -6};
    assert(!s5_tl_ae_start(&sequence, config, initial));
    config = iso_first;
    config.iso = (S5TlAeRange){4, 3};
    assert(!s5_tl_ae_start(&sequence, config, initial));
    config = iso_first;
    config.switch_frames = 0;
    assert(!s5_tl_ae_start(&sequence, config, initial));
    config = iso_first;
    config.priority = (S5TlAePriority)2;
    assert(!s5_tl_ae_start(&sequence, config, initial));
    config = iso_first;
    config.shutter = (S5TlAeRange){3, 3};
    assert(s5_tl_ae_start(&sequence, config, initial));
    expect_frame(&sequence, 5, 2, 3, 0);
    expect_frame(&sequence, INT16_MAX, 6, 3, INT16_MAX - 9);
    expect_frame(&sequence, INT16_MIN, -3, 3, INT16_MIN);
}

static void test_native_steps(void)
{
    assert(s5_tl_native_sv(1) == 85);
    assert(s5_tl_native_sv(2) == 171);
    assert(s5_tl_native_sv(27) == 2304);
    assert(s5_tl_native_tv(-1) == 86);
    assert(s5_tl_native_tv(1) == -85);
    assert(s5_tl_native_tv(18) == -1536);
    for (int16_t i = S5_TL_SHUTTER_MIN_STEP; i <= S5_TL_SHUTTER_MAX_STEP; ++i)
        assert(s5_tl_from_native_ev(-s5_tl_native_tv(i)) == i);
    for (int16_t i = S5_TL_ISO_MIN_STEP; i <= S5_TL_ISO_MAX_STEP; ++i)
        assert(s5_tl_from_native_ev(s5_tl_native_sv(i)) == i);
}

static void test_interval_and_camera_limits(void)
{
    assert(s5_tl_interval_shutter_max(1000) == -1);
    assert(s5_tl_interval_shutter_max(2000) == 2);
    assert(s5_tl_interval_shutter_max(30000) == 14);
    assert(s5_tl_interval_shutter_max(60000) == 17);
    assert(s5_tl_interval_shutter_max(65000) == 18);

    const S5TlAeConfig full = {
        .priority = S5_TL_AE_SHUTTER_FIRST,
        .iso = {0, 27},
        .shutter = {-42, 18},
        .switch_frames = 1,
    };
    S5TlAeConfig config = full;
    assert(s5_tl_native_limits(&config, 256, 257, 256 + 170, -1024, 3328, 2000));
    assert(config.iso.min == 1 && config.iso.max == 1);
    assert(config.shutter.min == -39 && config.shutter.max == 2);

    config = full;
    config.shutter.min = 3; /* Even the user's fastest shutter is 2 s. */
    assert(s5_tl_native_limits(&config, 0, 0, 2304, -1536, 3584, 1000));
    assert(config.shutter.min == -1 && config.shutter.max == -1);

    config = full;
    config.iso.min = 21;
    config.shutter.max = -40;
    assert(s5_tl_native_limits(&config, 0, 0, 1536, -1536, 3328, 0));
    assert(config.iso.min == 18 && config.iso.max == 18);
    assert(config.shutter.min == -39 && config.shutter.max == -39);

    config = full;
    assert(s5_tl_native_limits(&config, 0, 0, 2304, -1024, 3328, 0));
    assert(config.shutter.max == 12);
    config = full;
    assert(!s5_tl_native_limits(&config, 0, 5000, 5100, -1024, 3328, 0));
    config = full;
    assert(!s5_tl_native_limits(&config, 0, 0, 2304, -1024, -256, 1000));
}

int main(void)
{
    test_iso_first();
    test_shutter_first();
    test_delayed_switch();
    test_metering_gap();
    test_limits();
    test_native_steps();
    test_interval_and_camera_limits();
    puts("Time-lapse AE: 7 test groups passed");
    return 0;
}
