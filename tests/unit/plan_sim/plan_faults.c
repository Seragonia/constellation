/* The compile arena on os_sim: a fault at each fallible call of alloc, pin, list append and directory growth, and a
 * temp limit at every extent. The extents and slabs return to their start, and the next call works. */
#include "os_sim.h"
#include "plan_test.h"

enum : uint32_t { FAULT_OBJECTS = 600, FAULT_LIST = 1500, FAULT_CLASSES = 4 };
static const uint32_t fault_classes[FAULT_CLASSES] = {OS_SIM_CALL_READ, OS_SIM_CALL_WRITE, OS_SIM_CALL_PORT,
                                                      OS_SIM_CALL_COMMIT};

struct fault_run {
    struct plan_test *t;
    uint32_t klass;
    bool arm;
    enum os_sim_fault fault;
    uint64_t nth;
    cn_status result;
    cn_status after;
    uint64_t calls[FAULT_CLASSES];
    uint64_t leaked;
    uint64_t peak;
    uint32_t slabs;
};

/* Objects over several extents, a skip that grows the directory, a long list, and a tree with an Eager. */
static cn_status fault_scenario(struct plan_test *test)
{
    struct plan_arena *arena = &test->arena;
    plan_ref list = 0;
    for (uint32_t i = 0; i < FAULT_OBJECTS; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_arena_alloc(arena, 1000 + i, &ref));
        uint8_t *bytes = nullptr;
        CN_TRY(plan_arena_pin(arena, ref, (void **)&bytes));
        bytes[0] = (uint8_t)i;
        plan_arena_unpin(arena, ref);
        CN_TRY(plan_list_append(arena, &list, ref));
    }
    plan_arena_skip_extents(arena, PLAN_DIR_FANOUT);
    for (uint32_t i = 0; i < FAULT_LIST; i++) CN_TRY(plan_list_append(arena, &list, i + 1));
    plan_ref scan = 0, create = 0;
    CN_TRY(plan_node_new(arena, PLAN_OP_SCAN, &scan));
    CN_TRY(plan_effect_add(arena, scan, false, PLAN_EFFECT_NODE_EXISTENCE, PLAN_ID_ANY));
    CN_TRY(plan_node_new(arena, PLAN_OP_CREATE, &create));
    CN_TRY(plan_node_child_add(arena, create, scan));
    for (uint32_t i = 0; i < 4; i++) CN_TRY(plan_effect_add(arena, create, true, PLAN_EFFECT_LABEL, i));
    CN_TRY(plan_place_eager(arena, create));
    for (uint32_t i = 0; i < FAULT_OBJECTS; i += 7) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(arena, list, i, &ref));
        uint8_t *bytes = nullptr;
        CN_TRY(plan_arena_pin(arena, ref, (void **)&bytes));
        bool same = bytes[0] == (uint8_t)i;
        plan_arena_unpin(arena, ref);
        if (!same) return CN_ERR_INTERNAL;
    }
    return CN_OK;
}

// NOLINTNEXTLINE(readability-non-const-parameter): the body type buf_test_run takes.
static void fault_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct plan_test *test = run->t;
    uint64_t base[FAULT_CLASSES];
    for (uint32_t cls = 0; cls < FAULT_CLASSES; cls++) base[cls] = os_sim_calls(fault_classes[cls]);
    if (run->arm) os_sim_fail_nth(fault_classes[run->klass], base[run->klass] + run->nth, run->fault, CN_ERR_IO, false);
    run->result = fault_scenario(test);
    for (uint32_t cls = 0; cls < FAULT_CLASSES; cls++) run->calls[cls] = os_sim_calls(fault_classes[cls]) - base[cls];
    plan_arena_unpin_all(&test->arena);
    plan_arena_close(&test->arena);
    struct tmp_stats stats;
    tmp_space_stats(test->base.space, &stats);
    run->peak = stats.extents_peak;
    run->leaked = stats.extents_used;
    run->slabs = tmp_test_slabs(&test->base);
    // The next arena works.
    plan_ref ref = 0;
    run->after = plan_arena_open(&test->arena, &test->base.ctx);
    if (run->after == CN_OK) run->after = plan_arena_alloc(&test->arena, 64, &ref);
    plan_arena_close(&test->arena);
    (void)failed;
}

static bool fault_run_once(struct fault_run *run, uint64_t temp_max_bytes)
{
    static struct plan_test test;
    os_sim_reset(1);
    run->t = &test;
    if (plan_test_start(&test, temp_max_bytes) != CN_OK) return false;
    bool ok = buf_test_run(&test.base.base, 1, fault_body, run);
    plan_test_stop(&test);
    return ok;
}

CN_TEST(f_plan_arena_sweep)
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
    CN_CHECK(clean.result == CN_OK && clean.leaked == 0 && clean.after == CN_OK);
    uint32_t start_slabs = clean.slabs;
    for (uint32_t cls = 0; cls < FAULT_CLASSES; cls++) {
        for (uint32_t fault_idx = 0; fault_idx < fault_sizes[cls]; fault_idx++) {
            for (uint64_t nth = 1; nth <= clean.calls[cls]; nth++) {
                struct fault_run run = {.klass = cls, .arm = true, .fault = faults[cls][fault_idx], .nth = nth};
                CN_CHECK(fault_run_once(&run, 0));
                CN_CHECK(run.after == CN_OK && run.slabs == start_slabs);
                // Extents that a damaged or unreadable directory read names may stay counted as used. Nothing else may.
                bool damaged = cls == 0 || cls == 2 || faults[cls][fault_idx] == OS_SIM_LOST ||
                               faults[cls][fault_idx] == OS_SIM_MISDIRECT;
                CN_CHECK(run.leaked == 0 || damaged);
            }
        }
    }
}

CN_TEST(f_plan_arena_temp_full)
{
    struct fault_run clean = {.klass = 0};
    CN_CHECK(fault_run_once(&clean, 0));
    CN_CHECK(clean.result == CN_OK && clean.peak > 0);
    for (uint64_t k = 1; k <= clean.peak; k++) {
        struct fault_run run = {.klass = 0};
        CN_CHECK(fault_run_once(&run, k * TMP_EXTENT_BYTES));
        CN_CHECK(run.result == (k < clean.peak ? CN_ERR_TEMP_FULL : CN_OK) && run.leaked == 0);
    }
}
