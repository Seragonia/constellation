/* One seed replays the same bytes, and SplitMix64 matches its published first output for seed 0. */
#include "cn_test.h"

#include "tgen.h"

#include <string.h>

enum { SAMPLE_EDGES = 4096 };

static cn_status sample_edges(enum tgen_shape shape, uint64_t seed, uint64_t *out)
{
    tgen_edges gen;
    CN_TRY(tgen_edges_init(&gen, shape, seed, 1000003, SAMPLE_EDGES));
    for (uint64_t i = 0; i < SAMPLE_EDGES; i++) {
        CN_TRY(tgen_edges_next(&gen, &out[2 * i], &out[2 * i + 1]));
    }
    return CN_OK;
}

CN_TEST(x_tgen_determinism)
{
    static uint64_t first[2 * SAMPLE_EDGES];
    static uint64_t second[2 * SAMPLE_EDGES];
    static uint64_t other[2 * SAMPLE_EDGES];
    const enum tgen_shape shapes[2] = {TGEN_UNIFORM, TGEN_POWERLAW};
    for (uint32_t index = 0; index < 2; index++) {
        CN_CHECK(sample_edges(shapes[index], 7, first) == CN_OK);
        CN_CHECK(sample_edges(shapes[index], 7, second) == CN_OK);
        CN_CHECK(memcmp(first, second, sizeof first) == 0);
        CN_CHECK(sample_edges(shapes[index], 8, other) == CN_OK);
        CN_CHECK(memcmp(first, other, sizeof first) != 0);
    }
    tgen_rng rng;
    tgen_rng_seed(&rng, 0);
    CN_CHECK(tgen_rng_next(&rng) == 0xE220A8397B1DCDAFu);
}
