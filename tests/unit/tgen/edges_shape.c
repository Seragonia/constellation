/* Power-law endpoints halve with every doubling of the id, uniform endpoints split evenly, and bad node counts are
 * refused. */
#include "cn_test.h"

#include "tgen.h"

enum { SHAPE_NODES = 1u << 20, SHAPE_EDGES = 1u << 22, LOG_BINS = 21 };

CN_TEST(u_tgen_degree_shape)
{
    tgen_edges gen;
    CN_CHECK(tgen_edges_init(&gen, TGEN_POWERLAW, 3, SHAPE_NODES, SHAPE_EDGES) == CN_OK);
    uint64_t bins[LOG_BINS] = {0};
    uint64_t src;
    uint64_t dst;
    uint64_t produced = 0;
    while (tgen_edges_next(&gen, &src, &dst) == CN_OK) {
        CN_CHECK(src < SHAPE_NODES && dst < SHAPE_NODES);
        // Bin k holds ids whose id + 1 lies in [2^k, 2^(k+1)).
        bins[63 - __builtin_clzll(src + 1)]++;
        produced++;
    }
    CN_CHECK(produced == SHAPE_EDGES);
    for (uint32_t k = 0; k + 1 < 9; k++) {
        // The expected ratio is 1/2. A generator that is not power-law with exponent 2 misses this band.
        CN_CHECK(bins[k + 1] * 100 >= bins[k] * 42);
        CN_CHECK(bins[k + 1] * 100 <= bins[k] * 58);
    }

    CN_CHECK(tgen_edges_init(&gen, TGEN_UNIFORM, 3, SHAPE_NODES, SHAPE_EDGES) == CN_OK);
    uint64_t low_half = 0;
    while (tgen_edges_next(&gen, &src, &dst) == CN_OK) {
        if (src < SHAPE_NODES / 2) low_half++;
    }
    CN_CHECK(low_half * 100 >= (uint64_t)SHAPE_EDGES * 49);
    CN_CHECK(low_half * 100 <= (uint64_t)SHAPE_EDGES * 51);
}

CN_TEST(u_tgen_edges_refuse_bad_nodes)
{
    tgen_edges gen;
    CN_CHECK(tgen_edges_init(&gen, TGEN_UNIFORM, 1, 0, 10) == CN_ERR_ARGUMENT);
    CN_CHECK(tgen_edges_init(&gen, TGEN_POWERLAW, 1, (1ull << 53) + 1, 10) == CN_ERR_ARGUMENT);
    CN_CHECK(tgen_edges_init(&gen, TGEN_POWERLAW, 1, 1ull << 53, 10) == CN_OK);
}
