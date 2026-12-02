/* Helpers for the sch tests: a memory runtime with a scheduler, a start word, and a bounded wait for a count. */
#ifndef CN_SCH_TEST_H
#define CN_SCH_TEST_H

#include "cn_test.h"
#include "sch.h"

struct sch_test {
    mem_runtime *runtime;
    struct sch *sch;
};

/* Room for the scheduler's tables and worker scratch, the only fixed tables in these tests. */
static inline uint64_t sch_test_fixed_bytes(uint32_t, uint32_t, void *)
{
    return 2ull << 20;
}

static inline cn_status sch_test_start(struct sch_test *test, uint32_t n_workers)
{
    struct base_error error;
    const struct mem_terms terms = {.fixed_bytes = sch_test_fixed_bytes};
    *test = (struct sch_test){0};
    CN_TRY(mem_runtime_init(64ull << 20, n_workers, MEM_SCOPE_ENGINE, &terms, &test->runtime, &error));
    return sch_runtime_start(test->runtime, n_workers, &test->sch);
}

static inline void sch_test_stop(struct sch_test *test)
{
    sch_runtime_stop(test->sch);
    if (test->runtime != nullptr) mem_runtime_deinit(test->runtime);
}

/* Parks the host thread until *count reaches target or 10 s pass; true when it did. */
static inline bool sch_test_wait_count(_Atomic uint32_t *count, uint32_t target)
{
    uint64_t deadline = os_now_monotonic_ns() + 10000000000ull;
    uint32_t seen = 0;
    while ((seen = atomic_load_explicit(count, memory_order_acquire)) < target) {
        if (os_now_monotonic_ns() > deadline) return false;
        os_park(count, seen, 5);
    }
    return true;
}

/* Turns call this first: SCH_WAIT until the test opens the start word, so every task starts together. */
static inline bool sch_test_held(_Atomic uint32_t *start, struct sch_wait_desc *wait)
{
    if (atomic_load_explicit(start, memory_order_acquire) != 0) return false;
    sch_wait_arm(wait, start, 0);
    return true;
}

static inline void sch_test_open(struct sch *sch, _Atomic uint32_t *start)
{
    atomic_store_explicit(start, 1, memory_order_release);
    sch_wake(sch, start);
}

static inline void sch_test_busy(uint64_t nanoseconds)
{
    uint64_t end = os_now_monotonic_ns() + nanoseconds;
    while (os_now_monotonic_ns() < end) {
    }
}

#endif
