/* Helpers for the api tests: the controls of the doubles and a small open. */
#ifndef CN_API_TEST_H
#define CN_API_TEST_H

#include "api_internal.h"
#include "cn_test.h"

struct api_double {
    cn_status engine_fail;
    void (*on_open)(void); /* called inside an engine open, which holds the open lock */
    uint32_t engines_open;
    bool last_in_memory;
    cn_open_options last_options;
};
extern struct api_double api_double;

/* 64 MiB, 2 workers: small enough for many runtimes in one test. */
static inline cn_open_options api_test_options(void)
{
    return (cn_open_options){.struct_size = sizeof(cn_open_options), .memory_limit = 64ull << 20, .threads = 2};
}

static inline cn_status api_test_open(cn_db *database)
{
    cn_open_options options = api_test_options();
    return cn_open(nullptr, 0, &options, database, nullptr);
}

/* The live runtime, or null once the last database closed. */
static inline struct api_runtime *api_test_runtime(void)
{
    struct api_runtime *runtime = nullptr;
    if (api_enter(&runtime) == CN_OK) api_leave();
    return runtime;
}

#endif
