/* Helpers for the paged container tests: a temp space over the buf test pool, and element values computed from an
 * index. */
#ifndef CN_PC_TEST_H
#define CN_PC_TEST_H

#include "pc.h"
#include "tmp/tmp_test.h"

struct pc_test {
    struct tmp_test base;
};

static inline cn_status pc_test_start(struct pc_test *test, uint64_t temp_max_bytes)
{
    *test = (struct pc_test){0};
    CN_TRY(tmp_test_start(&test->base, 1, temp_max_bytes));
    test->base.ctx.runtime = test->base.base.runtime;
    return CN_OK;
}

static inline void pc_test_stop(struct pc_test *test)
{
    tmp_test_stop(&test->base);
}

/* The element bytes of an index: distinct for distinct indexes, never all zero. */
static inline void pc_test_value(uint64_t index, uint32_t elem, uint8_t *out)
{
    uint64_t val = (index + 1) * 0x9E3779B97F4A7C15ull;
    for (uint32_t i = 0; i < elem; i++) out[i] = (uint8_t)(val >> ((i % 8) * 8)) | 1;
}

#endif
