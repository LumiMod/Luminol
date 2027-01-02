/* Shared host and ARM test. Exercise the plugin's pure table operations without
 * registering hooks, reading camera RAM or publishing a table to the ISP. */
#include "../plugins/vidlut/vidlut.c"

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

/* The ISP rounds Y at 131/32 and Cb, Cr at 4 code values per step.
 * Check full-strength endpoints against the original 8-bit source samples. */
static uint32_t packed_sample(const uint8_t *v) {
    unsigned y = (v[0] * 32u + 65u) / 131u;
    unsigned cb = (v[1] + 2u) / 4u;
    unsigned cr = (v[2] + 2u) / 4u;
    return (y << 12) | ((cb < 64u ? cb : 63u) << 6) | (cr < 64u ? cr : 63u);
}

static Stage snapshot;

int test_vidlut(void) {
    const unsigned count = COUNT_OF(colors);
    const unsigned log_count = COUNT_OF(logs) - 1u;
    Pending p;
    CHECK(count > 0 && log_count > 0);
    CHECK(normal_mix(4) == 0 && normal_mix(0) == 1 && normal_mix(3) == 4);
    CHECK(!stage(2, 0, 0, 0, 0, 0, &p));
    CHECK(!stage(0, count, 0, 0, 0, 0, &p));
    CHECK(!stage(1, log_count, 0, 0, 0, 0, &p));
    CHECK(!stage(1, 0, 5, 0, 0, 0, &p));
    CHECK(!stage(0, 0, 0, count, 0, 0, &p));
    CHECK(!stage(0, 0, 0, 0, 5, 0, &p));
    CHECK(!stage(0, 0, 0, 0, 0, 2, &p));

    /* Every grid vertex must sample itself, including the top edge (256). */
    for (unsigned i = 0; i < 729; ++i) {
        unsigned xyz[3];
        for (unsigned c = 0; c < 3; ++c) xyz[c] = 4u * points[i][c];
        overlay(xyz, 0, 4);
        for (unsigned c = 0; c < 3; ++c) CHECK(xyz[c] == 4u * colors[0][i][c]);
    }

    /* The centre of the first cell gives all eight corners equal weight.
     * Find those corners by coordinate, independently of the LUT index map. */
    unsigned mid[3] = {64, 64, 64}, sum[3] = {0, 0, 0}, corners = 0;
    for (unsigned i = 0; i < 729; ++i) {
        if (points[i][0] > 32 || points[i][1] > 32 || points[i][2] > 32) continue;
        ++corners;
        for (unsigned c = 0; c < 3; ++c) sum[c] += colors[0][i][c];
    }
    CHECK(corners == 8);
    overlay(mid, 0, 4);
    for (unsigned c = 0; c < 3; ++c) CHECK(mid[c] == (sum[c] + 1u) / 2u);

    /* An in-flight reader owns the inactive buffer until it releases it. */
    current[0] = current[1] = 0;
    buffers[0][1].words[0] = 0xabcdeu;
    buffers[0][1].readers = 1;
    CHECK(!stage(0, 0, 3, 0, 0, 0, &p));
    CHECK(buffers[0][1].words[0] == 0xabcdeu && current[0] == 0);
    buffers[0][1].readers = 0;
    CHECK(stage(0, count - 1u, 3, 0, 0, 0, &p));
    CHECK(p.slot == 1 && current[0] == 0);
    current[0] = p.slot;

    /* V-Log at zero strength still uses the base transform, unlike standard. */
    CHECK(stage(1, 0, 0, 0, 0, 0, &p));
    CHECK(p.slot == 1 && current[1] == 0);
    current[1] = p.slot;
    snapshot.table = 0x55u;
    CHECK(copy_ready(&snapshot, 1));
    for (unsigned i = 0; i < 729; ++i) CHECK(snapshot.node[i] == packed_sample(logs[0][i]));
    CHECK(stage(1, log_count - 1u, 4, 0, 0, 0, &p));
    CHECK(p.slot == 0 && current[1] == 1);
    current[1] = p.slot;
    CHECK(copy_ready(&snapshot, 1));
    for (unsigned i = 0; i < 729; ++i) CHECK(snapshot.node[i] == packed_sample(logs[log_count][i]));
    CHECK(copy_ready(&snapshot, 0));
    for (unsigned i = 0; i < 729; ++i) CHECK(snapshot.node[i] == packed_sample(colors[count - 1u][i]));
    CHECK(snapshot.table == 0x55u);
    for (unsigned bank = 0; bank < 2; ++bank)
        for (unsigned slot = 0; slot < 2; ++slot) CHECK(!buffers[bank][slot].readers);
    return 0;
}

#ifdef S5_HOST_TEST
int main(void) { return test_vidlut(); }
#endif
