/* The longest latch wait under contention, in a binary of its own so its timing runs alone. */
#include "latch_test.h"

enum : uint32_t { LATCH_WAIT_TASKS = 16, LATCH_WAIT_SECONDS = 10, LATCH_WAIT_MAX_NS = 1000000 };

static void latch_wait_body(void *arg, uint32_t index, int *failed)
{
    struct latch_run *run = arg;
    struct buf_test *test = &run->test;
    uint64_t end = os_now_monotonic_ns() + LATCH_WAIT_SECONDS * 1000000000ull;
    for (uint32_t i = index; os_now_monotonic_ns() < end; i++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_PIN, &frame) == CN_OK);
        enum buf_mode mode = i % 8 == 0 ? BUF_EXCLUSIVE : BUF_SHARED;
        uint64_t start = os_now_monotonic_ns();
        buf_latch(test->pool, frame, mode);
        uint64_t waited = os_now_monotonic_ns() - start;
        _Atomic uint64_t *longest = &run->longest[mode == BUF_EXCLUSIVE];
        uint64_t seen = atomic_load_explicit(longest, memory_order_relaxed);
        while (waited > seen && !atomic_compare_exchange_weak_explicit(longest, &seen, waited, memory_order_relaxed,
                                                                       memory_order_relaxed)) {
        }
        uint32_t holders =
            atomic_fetch_add_explicit(&run->inside, mode == BUF_EXCLUSIVE ? 1000 : 1, memory_order_acq_rel);
        if (mode == BUF_EXCLUSIVE ? holders != 0 : holders >= 1000)
            atomic_fetch_add_explicit(&run->violations, 1, memory_order_relaxed);
        latch_spin(1000);
        atomic_fetch_sub_explicit(&run->inside, mode == BUF_EXCLUSIVE ? 1000 : 1, memory_order_acq_rel);
        buf_unfix(test->pool, frame, mode);
    }
}

CN_TEST(u_buf_latch_wait)
{
    static struct latch_run run;
    run = (struct latch_run){0};
    CN_CHECK(buf_test_start(&run.test, LATCH_WAIT_TASKS, 256ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "latch_wait", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, latch_setup_body, &run));
    CN_CHECK(buf_test_run(&run.test, LATCH_WAIT_TASKS, latch_wait_body, &run));
    CN_CHECK(buf_test_run(&run.test, 1, latch_close_body, &run));
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
    printf("  u_buf_latch_wait: longest shared %llu us, exclusive %llu us\n", (unsigned long long)run.longest[0] / 1000,
           (unsigned long long)run.longest[1] / 1000);
    CN_CHECK(run.violations == 0);
    CN_CHECK(run.longest[0] < LATCH_WAIT_MAX_NS && run.longest[1] < LATCH_WAIT_MAX_NS);
}
