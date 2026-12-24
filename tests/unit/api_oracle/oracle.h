/* Shared by the generated tests: a seeded generator, a bounded text and the environment's seed and rounds. */
#ifndef CN_ORACLE_H
#define CN_ORACLE_H

#include "../api_engine/engine_test.h"
#include "api_internal.h"

#include <stdarg.h>

struct rng {
    uint64_t state;
};

static inline uint64_t rng_next(struct rng *rng)
{
    uint64_t z = rng->state += 0x9e3779b97f4a7c15u;
    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9u;
    z = (z ^ z >> 27) * 0x94d049bb133111ebu;
    return z ^ z >> 31;
}

static inline uint32_t rng_below(struct rng *rng, uint32_t n)
{
    return (uint32_t)(rng_next(rng) % n);
}

static inline bool rng_percent(struct rng *rng, uint32_t percent)
{
    return rng_below(rng, 100) < percent;
}

enum : uint32_t { TEXT_MAX = 24576 };
struct text {
    uint32_t len;
    bool cut;
    char at[TEXT_MAX];
};

[[gnu::format(printf, 2, 3)]] static inline void put(struct text *text, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(text->at + text->len, TEXT_MAX - text->len, format, args);
    va_end(args);
    if (n < 0 || (uint32_t)n >= TEXT_MAX - text->len)
        text->cut = true;
    else
        text->len += (uint32_t)n;
}

/* CN_ORACLE_SEED and CN_ORACLE_ROUNDS lengthen or repeat a run. */
static inline uint64_t oracle_env(const char *name, uint64_t fallback)
{
    const char *value = cn_test_env(name);
    return value[0] == '\0' ? fallback : strtoull(value, nullptr, 10);
}

#endif
