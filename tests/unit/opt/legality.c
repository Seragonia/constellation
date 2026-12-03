/* Move legality: one hand-built crossing per row of the rule table, and ids that differ only past bit 32. */
#include "opt_test.h"

static bool may_move(struct plan_test *test, const struct opt_expr *expr, plan_ref node, bool down)
{
    plan_ref path = 0;
    bool ok = false;
    if (plan_list_append(&test->arena, &path, node) != CN_OK) return false;
    return opt_can_move(&test->arena, expr, path, down, &ok) == CN_OK && ok;
}

/* x.name read from a node: the key and the node's existence. */
static const struct plan_effect name_read[2] = {{.kind = PLAN_EFFECT_PROP_KEY, .id = 7},
                                                {.kind = PLAN_EFFECT_NODE_EXISTENCE, .id = PLAN_ID_ANY}};

static void legality_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct opt_expr read = {name_read, 2, 0};
    plan_ref arg0 = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    // List12[1,2]: x.name cannot be read after SET x.name; a SET of another key is no obstacle.
    plan_ref set = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, arg0, PT_WRITE(PROP_KEY, 7));
    CN_CHECK(!may_move(test, &read, set, false) && !may_move(test, &read, set, true));
    plan_ref other = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, arg0, PT_WRITE(PROP_KEY, 8));
    CN_CHECK(may_move(test, &read, other, false));
    // DELETE n: a late read of the deleted element's property would fail.
    plan_ref del = plan_test_node(test, PLAN_OP_DELETE, 1, 1, arg0, PT_WRITE(NODE_EXISTENCE, PLAN_ID_ANY));
    CN_CHECK(!may_move(test, &read, del, false));
    plan_ref del_rel = plan_test_node(test, PLAN_OP_DELETE, 1, 1, arg0, PT_WRITE(REL_EXISTENCE, PLAN_ID_ANY));
    CN_CHECK(may_move(test, &read, del_rel, false));
    // Eager: never, even for a read nothing writes.
    plan_ref eager = plan_test_node(test, PLAN_OP_EAGER, 1, 0, arg0);
    CN_CHECK(!may_move(test, &read, eager, false) && !may_move(test, &read, eager, true));
    // A SEQUENCE write reads through its own writes in either direction.
    plan_ref merge = plan_test_node(test, PLAN_OP_MERGE, 1, 1, arg0, PT_WRITE(PROP_KEY, 7));
    plan_test_set(test, merge, PLAN_ROW_ORDER_SEQUENCE);
    CN_CHECK(!may_move(test, &read, merge, true) && !may_move(test, &read, merge, false));
    // Apply whose inner side writes, Union with a writing branch: never; read-only ones: yes.
    plan_ref inner =
        plan_test_node(test, PLAN_OP_CREATE, 1, 1, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0), PT_WRITE(LABEL, 3));
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, arg0, inner);
    CN_CHECK(!may_move(test, &read, apply, false));
    plan_ref quiet = plan_test_node(test, PLAN_OP_APPLY, 2, 0, arg0, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0));
    CN_CHECK(may_move(test, &read, quiet, false));
    plan_ref branches = plan_test_node(test, PLAN_OP_UNION, 2, 0, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0), inner);
    CN_CHECK(!may_move(test, &read, branches, true));
    // An expression that may fail never moves below an operator that removes rows; a left join keeps every row.
    struct opt_expr failing = {name_read, 1, OPT_EXPR_MAY_FAIL};
    plan_ref filter = ot_filter(test, arg0, 0);
    CN_CHECK(!may_move(test, &failing, filter, true) && may_move(test, &failing, filter, false));
    CN_CHECK(may_move(test, &read, filter, true));
    plan_ref expand = ot_expand(test, arg0, 0, PLAN_DIR_OUT, 0);
    CN_CHECK(!may_move(test, &failing, expand, true));
    plan_ref inner_join = ot_join(test, PLAN_JOIN_INNER, arg0, arg0, true);
    plan_ref left_join = ot_join(test, PLAN_JOIN_LEFT, arg0, arg0, true);
    CN_CHECK(!may_move(test, &failing, inner_join, true) && may_move(test, &failing, left_join, true));
    plan_ref limit = ot_limit(test, arg0, false, false);
    CN_CHECK(!may_move(test, &failing, limit, true));
    // rand() and clocks never move at all.
    struct opt_expr dice = {nullptr, 0, OPT_EXPR_VOLATILE};
    plan_ref project = plan_test_node(test, PLAN_OP_PROJECT, 1, 0, arg0);
    CN_CHECK(!may_move(test, &dice, project, true) && !may_move(test, &dice, project, false));
    plan_ref empty = 0;
    bool ok = false;
    CN_CHECK(opt_can_move(&test->arena, &dice, empty, true, &ok) == CN_OK && ok);
    // A Limit crosses a Project only, and only when nothing below it writes.
    CN_CHECK(opt_limit_can_cross(&test->arena, project, false, &ok) == CN_OK && ok);
    CN_CHECK(opt_limit_can_cross(&test->arena, project, true, &ok) == CN_OK && !ok);
    CN_CHECK(opt_limit_can_cross(&test->arena, filter, false, &ok) == CN_OK && !ok);
    CN_CHECK(opt_limit_can_cross(&test->arena, expand, false, &ok) == CN_OK && !ok);
    // A path stops at its first refusal.
    plan_ref path = 0;
    CN_CHECK(plan_list_append(&test->arena, &path, other) == CN_OK &&
             plan_list_append(&test->arena, &path, set) == CN_OK);
    CN_CHECK(opt_can_move(&test->arena, &read, path, false, &ok) == CN_OK && !ok);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_legality)
{
    CN_CHECK(ot_run(legality_body));
}

static void map_set_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct opt_expr read = {name_read, 2, 0};
    plan_ref arg0 = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    // SET n += $m writes keys known at run time: a later n.k stays below it.
    plan_ref set = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, arg0, PT_WRITE(PROP_KEY, PLAN_ID_ANY));
    CN_CHECK(!may_move(test, &read, set, false));
    // A procedure with unknown effects conflicts with every read.
    plan_ref call = plan_test_node(test, PLAN_OP_PROCEDURE_CALL, 1, 1, arg0, PT_WRITE(ANY, 0));
    CN_CHECK(!may_move(test, &read, call, false));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_late_read_map_set)
{
    CN_CHECK(ot_run(map_set_body));
}

static void ids_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    const uint64_t low = 5, high = (1ull << 32) + 5;
    // Legality: a write of the high key does not block a read of the low one.
    struct plan_effect key = {.kind = PLAN_EFFECT_PROP_KEY, .id = low};
    struct opt_expr read = {&key, 1, 0};
    plan_ref arg0 = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    plan_ref set_high = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, arg0, PT_WRITE(PROP_KEY, high));
    plan_ref set_low = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, arg0, PT_WRITE(PROP_KEY, low));
    CN_CHECK(may_move(test, &read, set_high, false) && !may_move(test, &read, set_low, false));
    // Estimates: labels and types that differ past bit 32 read their own counts.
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
