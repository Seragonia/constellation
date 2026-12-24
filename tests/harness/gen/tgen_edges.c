/* Edge streams with uniform or power-law endpoints, one edge per call. */
#include "tgen.h"

static const uint64_t max_nodes = 1ull << 53;

static uint64_t powerlaw_node(tgen_rng *rng, uint64_t nodes)
{
    // The inverse of the CDF of a density proportional to x^-2 on [1, nodes + 1), so id + 1 = floor(x).
    double top = (double)nodes + 1.0;
    double position = 1.0 / (1.0 - tgen_rng_unit(rng) * (1.0 - 1.0 / top));
    uint64_t id = (uint64_t)position - 1;
    // Rounding at the top of the range could reach nodes, and the last id absorbs it.
    return id < nodes ? id : nodes - 1;
}

static uint64_t draw_node(tgen_edges *gen)
{
    if (gen->shape == TGEN_POWERLAW) return powerlaw_node(&gen->rng, gen->nodes);
    return tgen_rng_below(&gen->rng, gen->nodes);
}

cn_status tgen_edges_init(tgen_edges *gen, enum tgen_shape shape, uint64_t seed, uint64_t nodes, uint64_t edges)
{
    if (nodes == 0 || nodes > max_nodes) return CN_ERR_ARGUMENT;
    tgen_rng_seed(&gen->rng, seed);
    gen->shape = shape;
    gen->nodes = nodes;
    gen->remaining = edges;
    return CN_OK;
}

cn_status tgen_edges_next(tgen_edges *gen, uint64_t *src, uint64_t *dst)
{
    if (gen->remaining == 0) return CN_EOF;
    gen->remaining--;
    *src = draw_node(gen);
    *dst = draw_node(gen);
    return CN_OK;
}
