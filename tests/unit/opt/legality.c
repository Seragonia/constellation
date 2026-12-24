/* Ids which differ in the high 32 bits only. */
#include "opt_test.h"

static void ids_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    const uint64_t low = 5, high = (1ull << 32) + 5;
    // Labels and types differing past bit 32 read their own counts.
    ot_count(STAT_NODES, 0, 0, 100000);
    ot_count(STAT_NODES, low, 0, 10);
    ot_count(STAT_NODES, high, 0, 5000);
    ot_count(STAT_RELS, 0, 0, 1000000);
    ot_count(STAT_RELS, low, 0, 200000);
    ot_count(STAT_RELS, high, 0, 300000);
    plan_ref out = 0;
    static struct ot_rows rows;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_scan(test, ot_label(test, low), 0));
    CN_CHECK(ot_compile(test, root, 0, &out, nullptr) == CN_OK && ot_explain(test, out, &rows) &&
             rows.row[1].card.est == 10);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_scan(test, ot_label(test, high), 0));
    CN_CHECK(ot_compile(test, root, 0, &out, nullptr) == CN_OK && ot_explain(test, out, &rows) &&
             rows.row[1].card.est == 5000);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0,
                          ot_expand(test, ot_scan(test, ot_label(test, low), 0), high, PLAN_DIR_OUT, 0));
    CN_CHECK(ot_compile(test, root, 0, &out, nullptr) == CN_OK && ot_explain(test, out, &rows));
    CN_CHECK(ot_near(rows.row[1].card.est, 10.0 * 300000 / 100000) && rows.row[1].card.upper == 10.0 * 300000);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_ids_past_2_32)
{
    CN_CHECK(ot_run(ids_body));
}
