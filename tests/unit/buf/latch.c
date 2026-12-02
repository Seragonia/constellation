/* Frame latches through buf: exclusion between modes and ranks by page type. */
#include "latch_test.h"

/* Task 0 holds the page shared, then exclusive; task 1 shares it at once, then waits for the exclusive holder. */
static void latch_body(void *arg, uint32_t index, int *failed)
{
    struct latch_run *run = arg;
    struct buf_test *test = &run->test;
    buf_frame *frame = nullptr;
    if (index == 0) {
        CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_SHARED, &frame) == CN_OK);
        atomic_store_explicit(&run->step, 1, memory_order_release);
        CN_CHECK(latch_reach(run, 2));
        buf_unfix(test->pool, frame, BUF_SHARED);
        CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_EXCLUSIVE, &frame) == CN_OK);
        atomic_store_explicit(&run->step, 3, memory_order_release);
        CN_CHECK(latch_reach(run, 4));
        latch_spin(20000000);
        CN_CHECK(atomic_load_explicit(&run->inside, memory_order_acquire) == 0);
        buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
        return;
    }
    CN_CHECK(latch_reach(run, 1));
    CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_SHARED, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_SHARED);
    atomic_store_explicit(&run->step, 2, memory_order_release);
    CN_CHECK(latch_reach(run, 3));
    atomic_store_explicit(&run->step, 4, memory_order_release);
    CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_PIN, &frame) == CN_OK);
    buf_latch(test->pool, frame, BUF_SHARED);
    atomic_store_explicit(&run->inside, 1, memory_order_release);
    buf_unfix(test->pool, frame, BUF_SHARED);
}

/* A space-map page ranks above tree pages: latched under a tree page, never the reverse. */
static void latch_rank_body(void *arg, uint32_t, int *failed)
{
    struct latch_run *run = arg;
    struct buf_test *test = &run->test;
    buf_frame *tree = nullptr, *space_map = nullptr;
    CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_EXCLUSIVE, &tree) == CN_OK);
    CN_CHECK(buf_try_fix_resident(test->pool, run->db.slot, (fmt_pref){2, 0}, BUF_EXCLUSIVE, &space_map));
    CN_CHECK(os_rank_held() == (1u << OS_RANK_TREE_LATCH | 1u << OS_RANK_SPACE_MAP_LATCH));
    buf_unfix(test->pool, space_map, BUF_EXCLUSIVE);
    buf_unfix(test->pool, tree, BUF_EXCLUSIVE);
    if (strcmp(buf_test_mode(), "space_map_first") == 0) {
        CN_CHECK(buf_try_fix_resident(test->pool, run->db.slot, (fmt_pref){2, 0}, BUF_SHARED, &space_map));
        (void)buf_try_fix_resident(test->pool, run->db.slot, (fmt_pref){1, 0}, BUF_SHARED, &tree); // traps
    }
}

CN_TEST(u_buf_latch)
{
    static struct latch_run run;
    if (strcmp(buf_test_mode(), "") == 0) CN_CHECK(buf_test_child("u_buf_latch", "space_map_first") != 0);
    run = (struct latch_run){0};
    CN_CHECK(buf_test_start(&run.test, 2, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "latch", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, latch_setup_body, &run));
    CN_CHECK(buf_test_run(&run.test, 2, latch_body, &run));
    CN_CHECK(buf_test_run(&run.test, 1, latch_rank_body, &run));
    CN_CHECK(buf_test_run(&run.test, 1, latch_close_body, &run));
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
}
