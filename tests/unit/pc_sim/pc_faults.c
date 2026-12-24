/* The scenario of the paged containers on os_sim: every call of each class fails, or is short, zero, flipped, lost or
 * misdirected, in turn. Each run returns the first error, the error stays sticky, and the accounting returns to its
 * start. */
#include "os_sim.h"
#include "pc_test.h"

enum : uint32_t { FAULT_ELEMS = 1500, FAULT_CLASSES = 4, FAULT_RUN_FIRST = 7000000 };
static const uint32_t fault_classes[FAULT_CLASSES] = {OS_SIM_CALL_READ, OS_SIM_CALL_WRITE, OS_SIM_CALL_PORT,
                                                      OS_SIM_CALL_COMMIT};

struct fault_run {
    struct pc_test *test;
    uint32_t klass;
    bool arm;
    enum os_sim_fault fault;
    uint64_t nth;
    cn_status result;
    uint64_t calls[FAULT_CLASSES];
    uint64_t leaked;
    uint64_t peak;
};

/* A paged array with sparse and dense sets, a stack and a queue, read back along the way. Returns the first error. */
static cn_status fault_scenario(struct pc_test *test)
{
    struct pc_array arr = {0};
    struct pc_stack stk = {0};
    cn_status status = pc_array_open(&arr, &test->base.ctx, 8, 0);
    if (status != CN_OK) return status;
    status = pc_stack_open(&stk, &test->base.ctx, 8);
    if (status != CN_OK) {
        pc_array_close(&arr);
        return status;
    }
    for (uint64_t i = 0; i < FAULT_ELEMS && status == CN_OK; i++) {
        uint64_t index = i % 3 == 0 ? i * 4099 : i;
        uint64_t val = i + 1;
        status = pc_array_set(&arr, index, &val);
        if (status == CN_OK) status = pc_stack_push(&stk, &val);
    }
    for (uint64_t i = 0; i < FAULT_ELEMS && status == CN_OK; i++) {
        uint64_t got = 0;
        status = pc_array_get(&arr, i % 3 == 0 ? i * 4099 : i, &got);
    }
    /* A dense run is written and read back across leaves. A wrong value read without an error is a silent fault. */
    static uint64_t run[FAULT_ELEMS];
    for (uint64_t i = 0; i < FAULT_ELEMS; i++) run[i] = i * 7 + 3;
    if (status == CN_OK) status = pc_array_write_run(&arr, FAULT_RUN_FIRST, FAULT_ELEMS, run);
    if (status == CN_OK) status = pc_array_read_run(&arr, FAULT_RUN_FIRST, FAULT_ELEMS, run);
    for (uint64_t i = 0; i < FAULT_ELEMS && status == CN_OK; i++)
        if (run[i] != i * 7 + 3) status = CN_ERR_INTERNAL;
    pc_stack_close(&stk);
    pc_array_close(&arr);
    return status;
}

// NOLINTNEXTLINE(readability-non-const-parameter): buf_test_body takes a non-const failed
static void fault_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct pc_test *test = run->test;
    uint64_t base[FAULT_CLASSES];
    for (uint32_t klass = 0; klass < FAULT_CLASSES; klass++) base[klass] = os_sim_calls(fault_classes[klass]);
    if (run->arm) os_sim_fail_nth(fault_classes[run->klass], base[run->klass] + run->nth, run->fault, CN_ERR_IO, false);
    run->result = fault_scenario(test);
    for (uint32_t klass = 0; klass < FAULT_CLASSES; klass++)
        run->calls[klass] = os_sim_calls(fault_classes[klass]) - base[klass];
    struct tmp_stats stats;
    tmp_space_stats(test->base.space, &stats);
    run->peak = stats.extents_peak;
    run->leaked = stats.extents_used;
    (void)failed;
}

static bool fault_run_once(struct fault_run *run, uint64_t temp_max_bytes)
{
    static struct pc_test test;
    os_sim_reset(1);
    run->test = &test;
    if (pc_test_start(&test, temp_max_bytes) != CN_OK) return false;
    bool ok = buf_test_run(&test.base.base, 1, fault_body, run);
    pc_test_stop(&test);
    return ok;
}

CN_TEST(f_pc_fault_sweep)
{
    static const enum os_sim_fault faults[FAULT_CLASSES][5] = {
        {OS_SIM_FAIL, OS_SIM_FLIP},
        {OS_SIM_FAIL, OS_SIM_SHORT, OS_SIM_ZERO, OS_SIM_LOST, OS_SIM_MISDIRECT},
        {OS_SIM_FAIL},
        {OS_SIM_FAIL},
    };
    static const uint32_t fault_sizes[FAULT_CLASSES] = {2, 5, 1, 1};
    struct fault_run clean = {.klass = 0};
    CN_CHECK(fault_run_once(&clean, 0));
    CN_CHECK(clean.result == CN_OK && clean.leaked == 0);
    for (uint32_t klass = 0; klass < FAULT_CLASSES; klass++) {
        for (uint32_t fault = 0; fault < fault_sizes[klass]; fault++) {
            for (uint64_t nth = 1; nth <= clean.calls[klass]; nth++) {
                struct fault_run run = {.klass = klass, .arm = true, .fault = faults[klass][fault], .nth = nth};
                CN_CHECK(fault_run_once(&run, 0));
                /* A commit fault at open leads to the disk path (paged mode), so it may leave the scenario
                 * untouched. */
                CN_CHECK(run.result != CN_OK || klass == 3);
                CN_CHECK(run.result != CN_ERR_INTERNAL);
                /* Pages that a damaged or unreadable read names may stay counted as used. Nothing else may. */
                bool damaged = klass == 0 || klass == 2 || faults[klass][fault] == OS_SIM_LOST ||
                               faults[klass][fault] == OS_SIM_MISDIRECT;
                CN_CHECK(run.leaked == 0 || damaged);
            }
        }
    }
}

CN_TEST(f_pc_temp_full_every_extent)
{
    struct fault_run clean = {.klass = 0};
    CN_CHECK(fault_run_once(&clean, 0));
    CN_CHECK(clean.result == CN_OK && clean.peak > 0);
    for (uint64_t k = 1; k <= clean.peak; k++) {
        struct fault_run run = {.klass = 0};
        CN_CHECK(fault_run_once(&run, k * TMP_EXTENT_BYTES));
        if (k < clean.peak)
            CN_CHECK(run.result == CN_ERR_TEMP_FULL);
        else
            CN_CHECK(run.result == CN_OK);
    }
}
