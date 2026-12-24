/* Latch wait percentiles under contention, in a binary of its own so its timing runs alone. */
#include "latch_test.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

enum : uint32_t { LATCH_WAIT_TASKS = 16, LATCH_WAIT_SECONDS = 10, LATCH_WAIT_RUNS = 3 };
enum : uint64_t { LATCH_WAIT_TENTH_NS = 100000, LATCH_WAIT_TURN_NS = 1000000 };

/* One line per task and mode, so the counting adds no shared write to the measured loop. */
struct latch_wait_count {
    alignas(64) uint64_t waits;
    uint64_t over_tenth;
    uint64_t over_turn;
};

static struct latch_wait_count latch_wait_counts[LATCH_WAIT_TASKS][2];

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
        struct latch_wait_count *count = &latch_wait_counts[index][mode == BUF_EXCLUSIVE];
        count->waits++;
        count->over_tenth += waited >= LATCH_WAIT_TENTH_NS;
        count->over_turn += waited >= LATCH_WAIT_TURN_NS;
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

/* One timed run. *met says whether 99% of the waits of each mode stay under 100 us and 99.9% under 1 ms. */
static void latch_wait_measure(uint32_t tasks, bool *met, int *failed)
{
    static struct latch_run run;
    run = (struct latch_run){0};
    memset(latch_wait_counts, 0, sizeof(latch_wait_counts));
    CN_CHECK(buf_test_start(&run.test, tasks, 256ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "latch_wait", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, latch_setup_body, &run));
    CN_CHECK(buf_test_run(&run.test, tasks, latch_wait_body, &run));
    CN_CHECK(buf_test_run(&run.test, 1, latch_close_body, &run));
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
    CN_CHECK(run.violations == 0);
    static const char *const names[2] = {"shared", "exclusive"};
    *met = true;
    for (uint32_t mode = 0; mode < 2; mode++) {
        struct latch_wait_count sum = {0};
        for (uint32_t task = 0; task < tasks; task++) {
            sum.waits += latch_wait_counts[task][mode].waits;
            sum.over_tenth += latch_wait_counts[task][mode].over_tenth;
            sum.over_turn += latch_wait_counts[task][mode].over_turn;
        }
        printf("  b_buf_latch_wait: %u tasks, %s: %llu waits, %llu of 100 us or more, %llu of 1 ms or more, longest "
               "%llu us\n",
               tasks, names[mode], (unsigned long long)sum.waits, (unsigned long long)sum.over_tenth,
               (unsigned long long)sum.over_turn, (unsigned long long)run.longest[mode] / 1000);
        CN_CHECK(sum.waits >= 1000);
        *met = *met && sum.over_tenth * 100 <= sum.waits && sum.over_turn * 1000 <= sum.waits;
    }
}

/* The longest wait is not checked: Windows can keep a woken waiter or a running holder off the CPU for
 * milliseconds, and its own SRW lock shows the same tail (03-buffer.md). Another process can load every core for a
 * while, so the run is repeated; a latch that breaks the percentiles breaks them in every run. */
CN_TEST(b_buf_latch_wait)
{
    // More tasks than hardware threads would measure CPU sharing, not the latch.
    uint32_t tasks = LATCH_WAIT_TASKS;
#ifdef _WIN32
    uint32_t cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
#else
    uint32_t cpus = (uint32_t)sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (cpus < tasks) tasks = cpus;
    bool met = false;
    for (uint32_t attempt = 0; attempt < LATCH_WAIT_RUNS && !met; attempt++) {
        latch_wait_measure(tasks, &met, failed);
        if (*failed) return;
    }
    CN_CHECK(met);
}
