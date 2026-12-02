/* The page run of the latch tests: one tree page and one space-map page in a database file. */
#ifndef CN_LATCH_TEST_H
#define CN_LATCH_TEST_H

#include "buf_test.h"

struct latch_run {
    struct buf_test test;
    struct buf_test_file db;
    _Atomic uint32_t step;
    _Atomic uint32_t inside;
    _Atomic uint64_t longest[2]; /* shared, exclusive */
    _Atomic uint32_t violations;
};

/* Spins until run->step reaches step, at most 10 s. */
static inline bool latch_reach(struct latch_run *run, uint32_t step)
{
    uint64_t deadline = os_now_monotonic_ns() + 10000000000ull;
    while (atomic_load_explicit(&run->step, memory_order_acquire) < step)
        if (os_now_monotonic_ns() > deadline) return false;
    return true;
}

static inline void latch_spin(uint64_t nanoseconds)
{
    uint64_t end = os_now_monotonic_ns() + nanoseconds;
    while (os_now_monotonic_ns() < end) {
    }
}

static inline void latch_setup_body(void *arg, uint32_t, int *failed)
{
    struct latch_run *run = arg;
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_new(&run->test, &run->db, 1, 1, &frame) == CN_OK);
    buf_unfix(run->test.pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_new(run->test.pool, run->db.slot, 2, FMT_PAGE_SM_LEAF, 0, &frame) == CN_OK);
    buf_unfix(run->test.pool, frame, BUF_EXCLUSIVE);
}

static inline void latch_close_body(void *arg, uint32_t, int *)
{
    struct latch_run *run = arg;
    buf_discard_file(run->test.pool, run->db.slot);
}

#endif
