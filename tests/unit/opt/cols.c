/* Column remaps of the physical plan: the outer-row id of an Apply's inner sub-plan, and the most read columns of a
 * wide row first. */
#include "opt_test.h"

/* Gives node n value columns. */
static plan_ref with_columns(struct plan_test *test, plan_ref node, uint32_t n)
{
    plan_ref columns = 0;
    const struct plan_column column = {.type = {.tags = PLAN_TYPE_ANY_TAGS}, .kind = PLAN_COL_VALUE};
    for (uint32_t i = 0; i < n; i++)
        if (plan_list_append(&test->arena, &columns, OT_PARAMS(test, column)) != CN_OK) return 0;
    struct plan_node *pinned = nullptr;
    if (node == 0 || plan_node_pin(&test->arena, node, &pinned) != CN_OK) return 0;
    pinned->columns = columns;
    plan_node_unpin(&test->arena, node);
    return node;
}

static plan_ref col(struct plan_test *test, uint64_t index)
{
    return ot_expr(test, PLAN_EXPR_COLUMN, 0, index, 0, 0);
}

static uint64_t col_of(struct plan_test *test, plan_ref expr)
{
    struct plan_expr read;
    if (plan_arena_read(&test->arena, expr, &read, sizeof read) != CN_OK || read.kind != PLAN_EXPR_COLUMN)
        return UINT64_MAX;
    return read.arg;
}

static uint8_t first_kind(struct plan_test *test, const struct plan_node *node, uint64_t *n)
{
    plan_ref ref = 0;
    struct plan_column column = {0};
    if (plan_list_count(&test->arena, node->columns, n) != CN_OK || *n == 0 ||
        plan_list_get(&test->arena, node->columns, 0, &ref) != CN_OK ||
        plan_arena_read(&test->arena, ref, &column, sizeof column) != CN_OK)
        return 0;
    return column.kind;
}

/* The nth node down the first inputs from root, read into out. */
static bool down(struct plan_test *test, plan_ref root, uint32_t n, struct plan_node *out)
{
    plan_ref ref = root;
    for (uint32_t i = 0; i <= n; i++) {
        if (opt_node_read(&test->arena, ref, out) != CN_OK) return false;
        if (i < n && plan_list_get(&test->arena, out->children, 0, &ref) != CN_OK) return false;
    }
    return true;
}

/* MATCH (a) CALL { WITH a UNWIND a AS x WITH x WHERE x ORDER BY x RETURN count(x) }: Apply over a Scan of a, the
 * inner side Argument, Unwind, Filter, Sort and Aggregate; with limited, a Limit above the Sort. */
static plan_ref apply_plan(struct plan_test *test, bool limited)
{
    plan_ref inner = with_columns(test, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0), 1);
    plan_ref unwind = plan_test_node(test, PLAN_OP_UNWIND, 1, 0, inner);
    inner = with_columns(
        test, ot_set(test, unwind, OT_PARAMS(test, (struct plan_unwind){.list = col(test, 0), .out_col = 1}), 0, 0), 2);
    inner = with_columns(test, ot_filter(test, inner, col(test, 1)), 2);
    plan_ref keys = 0, args = 0, functions = 0;
    const struct plan_sort_key key = {.expr = col(test, 1)};
    if (plan_list_append(&test->arena, &keys, OT_PARAMS(test, key)) != CN_OK ||
        plan_list_append(&test->arena, &args, col(test, 1)) != CN_OK)
        return 0;
    plan_ref sort = plan_test_node(test, PLAN_OP_SORT, 1, 0, inner);
    inner = with_columns(test, ot_set(test, sort, OT_PARAMS(test, (struct plan_sort){.keys = keys}), 0, 0), 2);
    if (limited) inner = with_columns(test, ot_limit(test, inner, false), 2);
    const struct plan_agg_item item = {.func = 1, .args = args};
    if (plan_list_append(&test->arena, &functions, OT_PARAMS(test, item)) != CN_OK) return 0;
    plan_ref agg = plan_test_node(test, PLAN_OP_AGGREGATE, 1, 0, inner);
    inner = with_columns(test,
                         ot_set(test, agg, OT_PARAMS(test, (struct plan_aggregate){.functions = functions}), 0, 0), 1);
    struct plan_apply params = {.mark_col = PLAN_COL_NONE};
    if (plan_list_append(&test->arena, &params.arguments, 0) != CN_OK) return 0;
    plan_ref outer = with_columns(test, ot_scan(test, 0, 0), 1);
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, outer, inner);
    apply = with_columns(test, ot_set(test, apply, OT_PARAMS(test, params), PLAN_JOIN_INNER, 0), 2);
    struct plan_result result = {0};
    if (plan_list_append(&test->arena, &result.columns, 1) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, apply);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 1);
}

static void outer_row_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    ot_count(STAT_NODES, 0, 0, 1000);
    plan_ref out = 0, ref = 0;
    struct plan_node apply, agg, sort, filter, unwind, argument;
    CN_CHECK(ot_compile(test, apply_plan(test, false), 0, &out, nullptr) == CN_OK);
    CN_CHECK(down(test, out, 1, &apply) && apply.op == PLAN_OP_APPLY && !(apply.flags & PLAN_NODE_ONE_ROW_PER_CHUNK));
    CN_CHECK(plan_list_get(&test->arena, apply.children, 1, &ref) == CN_OK);
    CN_CHECK(down(test, ref, 0, &agg) && down(test, ref, 1, &sort) && down(test, ref, 2, &filter) &&
             down(test, ref, 3, &unwind) && down(test, ref, 4, &argument));
    CN_CHECK(agg.op == PLAN_OP_AGGREGATE && sort.op == PLAN_OP_SORT && filter.op == PLAN_OP_FILTER &&
             unwind.op == PLAN_OP_UNWIND && argument.op == PLAN_OP_ARGUMENT);
    // Every node of the inner side carries the id first, so it is one column wider.
    const struct plan_node *chain[5] = {&agg, &sort, &filter, &unwind, &argument};
    const uint64_t widths[5] = {2, 3, 3, 3, 2};
    for (uint32_t i = 0; i < 5; i++) {
        uint64_t n = 0;
        CN_CHECK(first_kind(test, chain[i], &n) == PLAN_COL_OUTER_ROW && n == widths[i]);
    }
    // The fields past the id moved by one, and the id leads the keys of the Sort and of the Aggregate.
    struct plan_unwind unwind_params;
    struct plan_filter filter_params;
    struct plan_sort sort_params;
    struct plan_sort_key key;
    struct plan_aggregate agg_params;
    struct plan_agg_item item;
    CN_CHECK(plan_arena_read(&test->arena, unwind.params, &unwind_params, sizeof unwind_params) == CN_OK &&
             col_of(test, unwind_params.list) == 1 && unwind_params.out_col == 2);
    CN_CHECK(plan_arena_read(&test->arena, filter.params, &filter_params, sizeof filter_params) == CN_OK &&
             col_of(test, filter_params.predicate) == 2);
    uint64_t n = 0;
    CN_CHECK(plan_arena_read(&test->arena, sort.params, &sort_params, sizeof sort_params) == CN_OK &&
             plan_list_count(&test->arena, sort_params.keys, &n) == CN_OK && n == 2);
    for (uint64_t i = 0; i < 2; i++) {
        CN_CHECK(plan_list_get(&test->arena, sort_params.keys, i, &ref) == CN_OK &&
                 plan_arena_read(&test->arena, ref, &key, sizeof key) == CN_OK && col_of(test, key.expr) == 2 * i);
    }
    CN_CHECK(plan_arena_read(&test->arena, agg.params, &agg_params, sizeof agg_params) == CN_OK &&
             plan_list_count(&test->arena, agg_params.keys, &n) == CN_OK && n == 1 &&
             plan_list_get(&test->arena, agg_params.keys, 0, &ref) == CN_OK && col_of(test, ref) == 0);
    CN_CHECK(plan_list_get(&test->arena, agg_params.functions, 0, &ref) == CN_OK &&
             plan_arena_read(&test->arena, ref, &item, sizeof item) == CN_OK &&
             plan_list_get(&test->arena, item.args, 0, &ref) == CN_OK && col_of(test, ref) == 2);
    // A Limit resets per outer row, so there is one outer row per chunk and no id.
    CN_CHECK(ot_compile(test, apply_plan(test, true), 0, &out, nullptr) == CN_OK);
    CN_CHECK(down(test, out, 1, &apply) && (apply.flags & PLAN_NODE_ONE_ROW_PER_CHUNK));
    CN_CHECK(plan_list_get(&test->arena, apply.children, 1, &ref) == CN_OK && down(test, ref, 0, &agg));
    CN_CHECK(first_kind(test, &agg, &n) == PLAN_COL_VALUE && n == 1);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_apply_outer_row)
{
    CN_CHECK(ot_run(outer_row_body));
}

/* count(x) over a column of a Scan, under a Result: grouped by that column with keyed, DISTINCT with distinct. With
 * two_args, the item takes the second column of the Scan too, as GROUP_CONCAT with a separator does. */
static plan_ref aggregate_plan(struct plan_test *test, bool keyed, bool distinct, bool two_args)
{
    struct plan_aggregate params = {0};
    struct plan_agg_item item = {.func = 1, .distinct = distinct};
    if (plan_list_append(&test->arena, &item.args, col(test, 0)) != CN_OK ||
        (two_args && plan_list_append(&test->arena, &item.args, col(test, 1)) != CN_OK) ||
        plan_list_append(&test->arena, &params.functions, OT_PARAMS(test, item)) != CN_OK ||
        (keyed && plan_list_append(&test->arena, &params.keys, col(test, 0)) != CN_OK))
        return 0;
    plan_ref input = with_columns(test, ot_scan(test, 0, 0), two_args ? 2 : 1);
    plan_ref agg = plan_test_node(test, PLAN_OP_AGGREGATE, 1, 0, input);
    agg = with_columns(test, ot_set(test, agg, OT_PARAMS(test, params), 0, 0), keyed ? 2 : 1);
    struct plan_result result = {0};
    if (plan_list_append(&test->arena, &result.columns, 0) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, agg);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 1);
}

/* An Aggregate with a key, or with a DISTINCT item, reads an AggFanout through a combining Sort on every column before
 * STATE. One with neither keeps its input. */
static void aggregate_input_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    ot_count(STAT_NODES, 0, 0, 1000);
    for (uint32_t shape = 0; shape < 3; shape++) {
        bool keyed = shape == 1, distinct = shape == 2;
        plan_ref out = 0, ref = 0;
        struct plan_node agg, sort, fanout, scan;
        struct plan_sort sort_params;
        struct plan_sort_key key;
        uint64_t n = 0;
        CN_CHECK(ot_compile(test, aggregate_plan(test, keyed, distinct, false), 0, &out, nullptr) == CN_OK);
        CN_CHECK(down(test, out, 1, &agg) && agg.op == PLAN_OP_AGGREGATE && down(test, out, 2, &sort));
        if (shape == 0) {
            CN_CHECK(sort.op == PLAN_OP_SCAN);
            continue;
        }
        const uint64_t n_keys = keyed ? 1 : 0;
        CN_CHECK(down(test, out, 3, &fanout) && down(test, out, 4, &scan) && scan.op == PLAN_OP_SCAN);
        CN_CHECK(sort.op == PLAN_OP_SORT && (sort.flags & PLAN_NODE_SORT_COMBINE) && sort.physical != 0);
        CN_CHECK(fanout.op == PLAN_OP_AGG_FANOUT && fanout.params == agg.params && fanout.physical != 0);
        CN_CHECK(plan_arena_read(&test->arena, sort.params, &sort_params, sizeof sort_params) == CN_OK &&
                 sort_params.combine == agg.params && plan_list_count(&test->arena, sort_params.keys, &n) == CN_OK &&
                 n == n_keys + PLAN_FANOUT_STATE);
        for (uint64_t i = 0; i < n; i++) {
            const uint64_t want = i == n_keys + PLAN_FANOUT_VALUE && !distinct ? n_keys + PLAN_FANOUT_ORDINAL : i;
            CN_CHECK(plan_list_get(&test->arena, sort_params.keys, i, &ref) == CN_OK &&
                     plan_arena_read(&test->arena, ref, &key, sizeof key) == CN_OK && col_of(test, key.expr) == want &&
                     !key.descending);
        }
        CN_CHECK(first_kind(test, &fanout, &n) == PLAN_COL_VALUE && n == n_keys + PLAN_FANOUT_COLUMNS);
        CN_CHECK(first_kind(test, &sort, &n) == PLAN_COL_VALUE && n == n_keys + PLAN_FANOUT_COLUMNS);
    }
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_aggregate_input)
{
    CN_CHECK(ot_run(aggregate_input_body));
}

/* A keyed Aggregate over an item of two arguments: the VALUE column is a list, which a SPARQL sort key cannot hold, so
 * it is a key only with a DISTINCT item. Otherwise its key slot takes the ORDINAL column. */
static void fanout_constant_args_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    ot_count(STAT_NODES, 0, 0, 1000);
    for (uint32_t shape = 0; shape < 2; shape++) {
        bool distinct = shape == 1;
        plan_ref out = 0, ref = 0;
        struct plan_node agg, sort;
        struct plan_sort sort_params;
        struct plan_sort_key key;
        uint64_t n = 0;
        CN_CHECK(ot_compile(test, aggregate_plan(test, true, distinct, true), 0, &out, nullptr) == CN_OK);
        CN_CHECK(down(test, out, 1, &agg) && agg.op == PLAN_OP_AGGREGATE && down(test, out, 2, &sort));
        CN_CHECK(sort.op == PLAN_OP_SORT && (sort.flags & PLAN_NODE_SORT_COMBINE));
        CN_CHECK(plan_arena_read(&test->arena, sort.params, &sort_params, sizeof sort_params) == CN_OK &&
                 plan_list_count(&test->arena, sort_params.keys, &n) == CN_OK && n == 1 + PLAN_FANOUT_STATE);
        const uint64_t want = distinct ? 1 + PLAN_FANOUT_VALUE : 1 + PLAN_FANOUT_ORDINAL;
        CN_CHECK(plan_list_get(&test->arena, sort_params.keys, 1 + PLAN_FANOUT_VALUE, &ref) == CN_OK &&
                 plan_arena_read(&test->arena, ref, &key, sizeof key) == CN_OK && col_of(test, key.expr) == want);
    }
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_fanout_constant_args)
{
    CN_CHECK(ot_run(fanout_constant_args_body));
}

/* A 600-column Project over a Scan, a Filter that reads columns 550 (twice) and 599, and a Result that returns 599, 550
 * and 3 with its bulk in 7. */
static plan_ref wide_plan(struct plan_test *test)
{
    plan_ref items = 0;
    for (uint64_t i = 0; i < 600; i++)
        if (plan_list_append(&test->arena, &items, ot_expr(test, PLAN_EXPR_PARAM, 0, i, 0, 0)) != CN_OK) return 0;
    plan_ref project = plan_test_node(test, PLAN_OP_PROJECT, 1, 0, with_columns(test, ot_scan(test, 0, 0), 1));
    project =
        with_columns(test, ot_set(test, project, OT_PARAMS(test, (struct plan_project){.items = items}), 0, 0), 600);
    plan_ref both = ot_expr(test, PLAN_EXPR_AND, 0, 0, 0, 3, col(test, 550), col(test, 599), col(test, 550));
    plan_ref filter = with_columns(test, ot_filter(test, project, both), 600);
    struct plan_result result = {0};
    const uint64_t returned[3] = {599, 550, 3};
    for (uint32_t i = 0; i < 3; i++)
        if (plan_list_append(&test->arena, &result.columns, returned[i]) != CN_OK) return 0;
    if (plan_list_append(&test->arena, &result.bulk, 7) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, filter);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 3);
}

static void wide_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    ot_count(STAT_NODES, 0, 0, 1000);
    plan_ref out = 0, ref = 0;
    struct plan_node root, filter, project;
    CN_CHECK(ot_compile(test, wide_plan(test), 0, &out, nullptr) == CN_OK);
    CN_CHECK(down(test, out, 0, &root) && down(test, out, 1, &filter) && down(test, out, 2, &project));
    CN_CHECK(root.op == PLAN_OP_RESULT && filter.op == PLAN_OP_FILTER && project.op == PLAN_OP_PROJECT);
    // 550 is read three times, 599 twice, and 3 and 7 once. The rest follow in column order.
    struct plan_project items;
    struct plan_expr item;
    const uint64_t first[5] = {550, 599, 3, 7, 0};
    CN_CHECK(plan_arena_read(&test->arena, project.params, &items, sizeof items) == CN_OK);
    for (uint32_t i = 0; i < 5; i++) {
        CN_CHECK(plan_list_get(&test->arena, items.items, i, &ref) == CN_OK &&
                 plan_arena_read(&test->arena, ref, &item, sizeof item) == CN_OK && item.arg == first[i]);
    }
    struct plan_filter filter_params;
    struct plan_expr both;
    CN_CHECK(plan_arena_read(&test->arena, filter.params, &filter_params, sizeof filter_params) == CN_OK &&
             plan_arena_read(&test->arena, filter_params.predicate, &both, sizeof both) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(plan_list_get(&test->arena, both.children, i, &ref) == CN_OK && col_of(test, ref) == (i == 1 ? 1 : 0));
    }
    struct plan_result result;
    CN_CHECK(plan_arena_read(&test->arena, root.params, &result, sizeof result) == CN_OK);
    const uint64_t returned[3] = {1, 0, 2};
    for (uint32_t i = 0; i < 3; i++) {
        uint64_t got = 0;
        CN_CHECK(plan_list_get(&test->arena, result.columns, i, &got) == CN_OK && got == returned[i]);
    }
    uint64_t bulk = 0;
    CN_CHECK(plan_list_get(&test->arena, result.bulk, 0, &bulk) == CN_OK && bulk == 3);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_cols_most_read)
{
    CN_CHECK(ot_run(wide_body));
}
