/* SplitMix64 stream and unbiased bounded draws. */
#include "tgen.h"

void tgen_rng_seed(tgen_rng *rng, uint64_t seed)
{
    rng->state = seed;
}

uint64_t tgen_rng_next(tgen_rng *rng)
{
    uint64_t mixed = (rng->state += 0x9E3779B97F4A7C15u);
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9u;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBu;
    return mixed ^ (mixed >> 31);
}

uint64_t tgen_rng_below(tgen_rng *rng, uint64_t bound)
{
    // Draws below this threshold would favour small residues. Rejecting them makes every residue equally likely.
    uint64_t threshold = (0u - bound) % bound;
    for (;;) {
        uint64_t draw = tgen_rng_next(rng);
        if (draw >= threshold) return draw % bound;
    }
}

double tgen_rng_unit(tgen_rng *rng)
{
    return (double)(tgen_rng_next(rng) >> 11) * 0x1.0p-53;
}
