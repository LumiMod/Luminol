/* Host ASan/UBSan-friendly checks for plugins/dofhud_inc/dof_math.h. */
#include <math.h>
#include <stdio.h>
#include "../plugins/dofhud_inc/dof_math.h"

static int fails;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        ++fails;
    }
}

static void check_rel(float got, float ref, float rel, const char *what) {
    float denom = (ref < 0.0f) ? -ref : ref;
    if (denom < 1e-6f) denom = 1e-6f;
    float err = (got > ref) ? (got - ref) : (ref - got);
    if (err / denom > rel) {
        fprintf(stderr, "FAIL: %s got=%.6f ref=%.6f\n", what, (double)got, (double)ref);
        ++fails;
    }
}

int main(void) {
    const float us[] = { 0.0f, 0.1f, 1.0f, 10.0f, 18.6f, 19.0f, 100.0f, 1000.0f };
    for (unsigned i = 0; i < sizeof(us) / sizeof(us[0]); ++i) {
        float ref = (float)log2(1.0 + (double)us[i]);
        check_rel(dof_log2_1p(us[i]), ref, 1e-3f, "log2_1p");
    }

    check(dof_alpha_from_pct(20) == 51u, "alpha 20%");

    /* Guarded log2_1p inputs: non-positive / NaN / huge must stay finite. */
    check(dof_log2_1p(0.0f) == 0.0f, "log2_1p zero");
    check(dof_log2_1p(-1.0f) == 0.0f, "log2_1p negative");
    check(dof_log2_1p(NAN) == 0.0f, "log2_1p NaN");
    {
        float linf = dof_log2_1p(INFINITY);
        check(linf > 28.0f && linf < 31.0f, "log2_1p INF finite");
        float lcap = dof_log2_1p(1.0e9f);
        check(lcap > 28.0f && lcap < 31.0f, "log2_1p cap finite");
    }
    check(dof_alpha_from_pct(60) == 153u, "alpha 60%");
    check(dof_alpha_from_pct(90) == 230u, "alpha 90%");
    check(dof_alpha_from_pct(0) == 51u, "alpha clamp low");
    check(dof_alpha_from_pct(100) == 230u, "alpha clamp high");

    float df94   = dof_df_from_u(0.94f);
    float df949  = dof_df_from_u(0.949f);
    float df95   = dof_df_from_u(0.95f);
    float df99   = dof_df_from_u(0.99f);
    float df9903 = dof_df_from_u(0.9903f);
    check(df94 > 0.0f && df94 < df949, "df monotonic below hyperfocal");
    check(df949 < df95 && df95 < df99, "df stays continuous through 0.95");
    check(df99 < 30.0f, "df is below the DFD ceiling before 0.9903");
    check(df9903 == 30.0f, "df reaches the 30-code ceiling at 0.9903");
    check(dof_df_from_u(1.0f) == 30.0f, "df beyond hyperfocal is capped at 30");

    if (fails) {
        fprintf(stderr, "%d dofhud math check(s) failed\n", fails);
        return 1;
    }
    printf("ALL DOFHUD MATH HOST TESTS PASSED!\n");
    return 0;
}
