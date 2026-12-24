/* Eager placement on hand-built plans, read-only proofs, and effect ids past 2^32. */
#include "plan_test.h"

#define ANY_ID PLAN_ID_ANY

static void eager_cases_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    // Create3[3,4]: MATCH (n) CREATE (): the scan would see the created nodes.
    plan_ref scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    plan_ref create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, scan, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, create);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Create 2Eager3 3Scan"));
    // A label scan that the created label cannot reach needs none.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(LABEL, 1));
    create = plan_test_node(test, PLAN_OP_CREATE, 1, 2, scan, PT_WRITE(NODE_EXISTENCE, ANY_ID), PT_WRITE(LABEL, 2));
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, create);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Create 2Scan"));
    // Merge1[14] and Merge5[20,21]: MATCH (a) MERGE (b:B). The merge reads its own writes, but the scan must not.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    plan_ref merge = plan_test_node(test, PLAN_OP_MERGE, 1, 3, scan, PT_READ(LABEL, 3),
                                    PT_WRITE(NODE_EXISTENCE, ANY_ID), PT_WRITE(LABEL, 3));
    plan_test_set(test, merge, PLAN_ROW_ORDER_SEQUENCE);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, merge);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Merge 2Eager3 3Scan"));
    // List12[1,2]: the projected old names are fixed before the SET writes the key.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    plan_ref project = plan_test_node(test, PLAN_OP_PROJECT, 1, 1, scan, PT_READ(PROP_KEY, 7));
    plan_ref set = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, project, PT_WRITE(PROP_KEY, 7));
    plan_test_set(test, set, PLAN_ROW_ORDER_SEQUENCE);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, set);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1SetProperty 2Eager3 3Project 4Scan"));
    // grafeo#808: two CREATE clauses, then a read. Both writes finish before it, behind one Eager.
    plan_ref argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    plan_ref first = plan_test_node(test, PLAN_OP_CREATE, 1, 1, argument, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    plan_ref second = plan_test_node(test, PLAN_OP_CREATE, 1, 1, first, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    plan_ref filter = plan_test_node(test, PLAN_OP_FILTER, 1, 1, second, PT_READ(NODE_EXISTENCE, ANY_ID));
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, filter);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Filter 2Eager1 3Create 4Create 5Argument"));
    // A SET that reads what it writes, first outside Cypher's in-sequence rule, then with it.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    set = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 2, scan, PT_READ(PROP_KEY, 3), PT_WRITE(PROP_KEY, 3));
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, set);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1SetProperty 2Eager2 3Scan"));
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    set = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 2, scan, PT_READ(PROP_KEY, 3), PT_WRITE(PROP_KEY, 3));
    plan_test_set(test, set, PLAN_ROW_ORDER_SEQUENCE);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, set);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1SetProperty 2Scan"));
    // DELETE then MERGE.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    plan_ref del = plan_test_node(test, PLAN_OP_DELETE, 1, 1, scan, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    merge = plan_test_node(test, PLAN_OP_MERGE, 1, 2, del, PT_READ(NODE_EXISTENCE, ANY_ID), PT_WRITE(LABEL, 4));
    plan_test_set(test, merge, PLAN_ROW_ORDER_SEQUENCE);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, merge);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Merge 2Eager1 3Delete 4Eager3 5Scan"));
    // A UNION with a writing branch: the later branch sees the writes of the earlier one.
    argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, argument, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    project = plan_test_node(test, PLAN_OP_PROJECT, 1, 0, scan);
    plan_ref union_node = plan_test_node(test, PLAN_OP_UNION, 2, 0, create, project);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, union_node);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Union 2Eager5 3Create 4Argument 2Project 3Scan"));
    struct plan_node copy = {0};
    struct plan_node *pinned = nullptr;
    CN_CHECK(plan_node_pin(&test->arena, union_node, &pinned) == CN_OK);
    copy = *pinned;
    plan_node_unpin(&test->arena, union_node);
    CN_CHECK(copy.flags & PLAN_NODE_ORDERED_BRANCHES);
    // A write under LIMIT 0 still runs for every row.
    argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, argument, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    plan_ref limit = plan_test_node(test, PLAN_OP_LIMIT, 1, 0, create);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, limit);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Limit 2Eager4 3Create 4Argument"));
    // A Sort between the scan and the write already consumes the scan.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    plan_ref sort = plan_test_node(test, PLAN_OP_SORT, 1, 0, scan);
    create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, sort, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, create);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Create 2Sort 3Scan"));
    // Unknown effects conflict with everything.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(LABEL, 9));
    plan_ref call = plan_test_node(test, PLAN_OP_PROCEDURE_CALL, 1, 1, scan, PT_WRITE(ANY, 0));
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, call);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1ProcedureCall 2Eager3 3Scan"));
    // Placing twice adds nothing.
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1ProcedureCall 2Eager3 3Scan"));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_plan_eager_cases)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, eager_cases_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static void apply_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    // MATCH (n) CALL { CREATE (:N) }: the inner side runs once per outer chunk, so the outer scan is read whole first.
    plan_ref scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    plan_ref argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    plan_ref create =
        plan_test_node(test, PLAN_OP_CREATE, 1, 2, argument, PT_WRITE(NODE_EXISTENCE, ANY_ID), PT_WRITE(LABEL, 5));
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, scan, create);
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, apply);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Apply 2Eager3 3Scan 2Create 3Argument"));
    // An outer scan of another label needs none.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(LABEL, 6));
    argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, argument, PT_WRITE(LABEL, 5));
    apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, scan, create);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, apply);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Apply 2Scan 2Create 3Argument"));
    // MATCH (n) FOREACH (x IN list | CREATE (:N)) RETURN n LIMIT 1: the Aggregate that gives the body its one row ends
    // one run of it. The outer Scan reads on between two runs, and the Limit would stop them.
    scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, ANY_ID));
    argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, argument, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    plan_ref one = plan_test_node(test, PLAN_OP_AGGREGATE, 1, 0, create);
    apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, scan, one);
    plan_ref limit = plan_test_node(test, PLAN_OP_LIMIT, 1, 0, apply);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, limit);
    const char *want = "0Result 1Limit 2Eager4 3Apply 4Eager3 5Scan 4Aggregate 5Create 6Argument";
    CN_CHECK(plan_test_shape_is(test, root, want));
    CN_CHECK(plan_test_shape_is(test, root, want));
    // An Eager in the body separates no more than an Aggregate: a read of the body, then one after it.
    argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, argument, PT_WRITE(NODE_EXISTENCE, ANY_ID));
    plan_ref read = plan_test_node(test, PLAN_OP_SCAN, 1, 1, create, PT_READ(NODE_EXISTENCE, ANY_ID));
    argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, argument, read);
    scan = plan_test_node(test, PLAN_OP_SCAN, 1, 1, apply, PT_READ(NODE_EXISTENCE, ANY_ID));
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, scan);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Scan 2Eager1 3Apply 4Argument 4Scan 5Eager1 6Create 7Argument"));
}

CN_TEST(u_plan_apply_halloween)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, apply_body, &test));
    plan_test_stop(&test);
}

/* A plan that holds oper with the inputs that it needs, with Arguments below. */
static plan_ref readonly_plan(struct plan_test *test, uint16_t oper, bool write, uint8_t kind)
{
    uint32_t inputs = 1;
    if (oper == PLAN_OP_ARGUMENT || oper == PLAN_OP_VALUES) inputs = 0;
    if (oper == PLAN_OP_JOIN || oper == PLAN_OP_HASH_JOIN || oper == PLAN_OP_APPLY || oper == PLAN_OP_MINUS ||
        oper == PLAN_OP_UNION)
        inputs = 2;
    plan_ref node = 0;
    if (plan_node_new(&test->arena, oper, &node) != CN_OK) return 0;
    for (uint32_t i = 0; i < inputs; i++) {
        plan_ref argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
        if (argument == 0 || plan_node_child_add(&test->arena, node, argument) != CN_OK) return 0;
    }
    if (write && plan_effect_add(&test->arena, node, true, kind, 1) != CN_OK) return 0;
    return node;
}

static bool readonly_of(struct plan_test *test, plan_ref root, bool *readonly)
{
    struct base_error error;
    if (root == 0 || plan_validate(&test->arena, root, &error) != CN_OK) return false;
    *readonly = plan_readonly(&test->arena, root);
    return true;
}

static void readonly_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    bool readonly = false;
    for (uint16_t op = PLAN_OP_ARGUMENT; op < PLAN_OP_COUNT; op++) {
        if (op == PLAN_OP_EXPLAIN) continue;
        CN_CHECK(readonly_of(test, readonly_plan(test, op, false, 0), &readonly) && readonly);
        plan_ref written = readonly_plan(test, op, true, PLAN_EFFECT_LABEL);
        CN_CHECK(readonly_of(test, written, &readonly) && !readonly);
        // Under Explain every plan is read-only.
        plan_ref explain =
            plan_test_node(test, PLAN_OP_EXPLAIN, 1, 0, readonly_plan(test, op, true, PLAN_EFFECT_LABEL));
        CN_CHECK(readonly_of(test, explain, &readonly) && readonly);
    }
    // A procedure that doesn't have the read-only flag, or an export of a file.
    static const uint8_t kinds[] = {PLAN_EFFECT_ANY, PLAN_EFFECT_FILE};
    for (uint32_t i = 0; i < sizeof kinds; i++) {
        plan_ref call = readonly_plan(test, PLAN_OP_PROCEDURE_CALL, true, kinds[i]);
        plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, call);
        CN_CHECK(readonly_of(test, root, &readonly) && !readonly);
    }
    // A read-only verdict belongs to the root that was validated.
    plan_ref reader = readonly_plan(test, PLAN_OP_SCAN, false, 0);
    CN_CHECK(readonly_of(test, reader, &readonly) && readonly && !plan_readonly(&test->arena, reader + 8));
    // A plan with a wrong number of inputs is refused.
    plan_ref lonely = plan_test_node(test, PLAN_OP_JOIN, 1, 0, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0));
    struct base_error error;
    CN_CHECK(plan_validate(&test->arena, lonely, &error) == CN_ERR_INTERNAL && error.detail == PLAN_OP_JOIN);
    CN_CHECK(!plan_readonly(&test->arena, lonely));
    // Output columns are on every node or on none: a Create without them over a Scan that has one is refused. An
    // operator that may add no column, and any operator over an empty row, need none. An Eager takes those of its
    // input.
    plan_ref scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, PLAN_ID_ANY));
    plan_ref create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, scan, PT_WRITE(NODE_EXISTENCE, PLAN_ID_ANY));
    plan_ref column = 0;
    struct plan_node *pinned = nullptr;
    CN_CHECK(plan_arena_alloc(&test->arena, sizeof(struct plan_column), &column) == CN_OK);
    CN_CHECK(plan_node_pin(&test->arena, scan, &pinned) == CN_OK);
    CN_CHECK(plan_list_append(&test->arena, &pinned->columns, column) == CN_OK);
    plan_ref columns = pinned->columns;
    plan_node_unpin(&test->arena, scan);
    CN_CHECK(plan_validate(&test->arena, create, &error) == CN_ERR_INTERNAL && error.detail == PLAN_OP_CREATE);
    CN_CHECK(plan_node_pin(&test->arena, create, &pinned) == CN_OK);
    pinned->columns = columns;
    plan_node_unpin(&test->arena, create);
    plan_ref empty = plan_test_node(test, PLAN_OP_LIMIT, 1, 0, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0));
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, create, empty);
    CN_CHECK(plan_node_pin(&test->arena, apply, &pinned) == CN_OK);
    pinned->columns = columns;
    plan_node_unpin(&test->arena, apply);
    CN_CHECK(plan_test_shape_is(test, apply, "0Apply 1Create 2Eager3 3Scan 1Limit 2Argument"));
}

CN_TEST(u_plan_readonly_proof)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, readonly_body, &test));
    plan_test_stop(&test);
}

static void ids_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static const uint8_t kinds[] = {PLAN_EFFECT_LABEL, PLAN_EFFECT_TYPE, PLAN_EFFECT_PROP_KEY, PLAN_EFFECT_INDEX};
    const uint64_t high = (1ull << 32) + 5;
    for (uint32_t i = 0; i < sizeof kinds; i++) {
        for (uint32_t same = 0; same < 2; same++) {
            plan_ref scan = plan_test_node(test, PLAN_OP_SCAN, 0, 0);
            plan_ref filter = plan_test_node(test, PLAN_OP_FILTER, 1, 1, scan,
                                             (struct plan_test_effect){kinds[i], false, same ? high : 5});
            plan_ref set = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, filter,
                                          (struct plan_test_effect){kinds[i], true, high});
            plan_test_set(test, set, PLAN_ROW_ORDER_SEQUENCE);
            plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, set);
            CN_CHECK(plan_test_shape_is(test, root,
                                        same ? "0Result 1SetProperty 2Eager3 3Filter 4Scan"
                                             : "0Result 1SetProperty 2Filter 3Scan"));
        }
    }
}

CN_TEST(u_plan_effect_ids_past_2_32)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, ids_body, &test));
    plan_test_stop(&test);
}
