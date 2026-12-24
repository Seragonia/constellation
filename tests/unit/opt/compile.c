/* The compile task on hand-built logical plans: estimates, the rewrites, recorded counts, turns, faults and cancel. */
#include "opt_test.h"

static bool ops_are(const struct ot_rows *rows, uint32_t n, const uint16_t *ops)
{
    if (rows->n != n) return false;
    for (uint32_t i = 0; i < n; i++)
        if (rows->row[i].op != ops[i]) return false;
    return true;
}

static bool compiled_ops(struct plan_test *test, plan_ref root, uint32_t flags, uint32_t n, const uint16_t *ops)
{
    plan_ref out = 0;
    static struct ot_rows rows;
    return ot_compile(test, root, flags, &out, nullptr) == CN_OK && ot_explain(test, out, &rows) &&
           ops_are(&rows, n, ops);
}

static void base_counts(void)
{
    ot_count(STAT_NODES, 0, 0, 10000);
    ot_count(STAT_NODES, 1, 0, 100);
    ot_count(STAT_NODES, 2, 0, 10);
    ot_count(STAT_RELS, 0, 0, 50000);
    ot_count(STAT_RELS, 4, 0, 20000);
    ot_count(STAT_PROP_VALUES, 9, PLAN_ELEMENT_NODE, 2500);
}

static void limit_sort_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    static const uint16_t top_k[] = {PLAN_OP_RESULT, PLAN_OP_TOP_K, PLAN_OP_SCAN};
    static const uint16_t kept[] = {PLAN_OP_RESULT, PLAN_OP_LIMIT, PLAN_OP_SORT, PLAN_OP_SCAN};
    plan_ref root =
        plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_limit(test, ot_sort(test, ot_scan(test, 0, 0)), false));
    CN_CHECK(compiled_ops(test, root, 0, 3, top_k));
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_limit(test, ot_sort(test, ot_scan(test, 0, 0)), true));
    CN_CHECK(compiled_ops(test, root, 0, 4, kept));
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_limit(test, ot_sort(test, ot_scan(test, 0, 0)), false));
    CN_CHECK(compiled_ops(test, root, OPT_REWRITES_OFF, 4, kept));
    // The TopK carries the sort keys, the limit, and the reads of both operators that it replaces.
    plan_ref limit = ot_limit(test, ot_sort(test, ot_scan(test, 0, 0)), false);
    CN_CHECK(plan_effect_add(&test->arena, limit, false, PLAN_EFFECT_PROP_KEY, 3) == CN_OK);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, limit);
    plan_ref out = 0, top = 0;
    struct plan_node node;
    struct plan_sort params;
    CN_CHECK(ot_compile(test, root, 0, &out, nullptr) == CN_OK && opt_node_read(&test->arena, out, &node) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, node.children, 0, &top) == CN_OK &&
             opt_node_read(&test->arena, top, &node) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, node.params, &params, sizeof params) == CN_OK);
    CN_CHECK(params.keys != 0 && params.limit != 0 && (node.flags & PLAN_NODE_SORT_LIMIT));
    CN_CHECK(node.reads.inline_entries[0].kind == PLAN_EFFECT_PROP_KEY && node.reads.inline_entries[0].id == 3);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_limit_sort)
{
    CN_CHECK(ot_run(limit_sort_body));
}

static bool apply_marked(struct plan_test *test, plan_ref inner)
{
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, ot_scan(test, 0, 0), inner);
    struct plan_apply params = {.mark_col = PLAN_COL_NONE};
    if (plan_list_append(&test->arena, &params.arguments, 0) != CN_OK) return false;
    apply = ot_set(test, apply, OT_PARAMS(test, params), PLAN_JOIN_INNER, 0);
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, apply);
    plan_ref out = 0, child = 0;
    struct plan_node node;
    if (ot_compile(test, root, 0, &out, nullptr) != CN_OK || opt_node_read(&test->arena, out, &node) != CN_OK)
        return false;
    if (plan_list_get(&test->arena, node.children, 0, &child) != CN_OK ||
        opt_node_read(&test->arena, child, &node) != CN_OK)
        return false;
    return node.op == PLAN_OP_APPLY && (node.flags & PLAN_NODE_ONE_ROW_PER_CHUNK);
}

static void apply_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    // A TopK that the optimizer made inside the inner side, and a Join: one outer row per chunk.
    CN_CHECK(apply_marked(test, ot_limit(test, ot_sort(test, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0)), false)));
    plan_ref argument = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    CN_CHECK(apply_marked(test, ot_join(test, PLAN_JOIN_INNER, argument, ot_scan(test, 0, 0), false)));
    // Projections and expansions keep the chunked mode.
    CN_CHECK(
        !apply_marked(test, plan_test_node(test, PLAN_OP_PROJECT, 1, 0, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0))));
    CN_CHECK(!apply_marked(test, ot_expand(test, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0), 4, PLAN_DIR_OUT, 0)));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_apply_chunk_mark)
{
    CN_CHECK(ot_run(apply_body));
}

static struct plan_card join_card(struct plan_test *test, uint8_t kind, bool keyed)
{
    plan_ref join =
        ot_join(test, kind, ot_scan(test, ot_label(test, 1), 0), ot_scan(test, ot_label(test, 2), 0), keyed);
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, join);
    plan_ref out = 0;
    static struct ot_rows rows;
    if (ot_compile(test, root, 0, &out, nullptr) != CN_OK || !ot_explain(test, out, &rows))
        return (struct plan_card){-1, -1, -1};
    return rows.row[1].card;
}

static bool card_is(struct plan_card item, double est, double lower, double upper)
{
    return ot_near(item.est, est) && ot_near(item.lower, lower) && ot_near(item.upper, upper);
}

static void join_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    // 100 rows on the left and 10 on the right.
    CN_CHECK(card_is(join_card(test, PLAN_JOIN_INNER, true), 10, 0, 1000));
    CN_CHECK(card_is(join_card(test, PLAN_JOIN_CROSS, false), 1000, 0, 1000));
    CN_CHECK(card_is(join_card(test, PLAN_JOIN_LEFT, true), 100, 100, 1100));
    CN_CHECK(card_is(join_card(test, PLAN_JOIN_MARK, true), 100, 100, 100));
    CN_CHECK(card_is(join_card(test, PLAN_JOIN_SEMI, true), 50, 0, 100));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_left_join_card)
{
    CN_CHECK(ot_run(join_body));
}

static struct plan_card root_card(struct plan_test *test, plan_ref top, uint8_t *stats)
{
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, top);
    plan_ref out = 0;
    static struct ot_rows rows;
    if (ot_compile(test, root, 0, &out, nullptr) != CN_OK || !ot_explain(test, out, &rows))
        return (struct plan_card){-1, -1, -1};
    if (stats != nullptr) *stats = rows.row[1].stats;
    return rows.row[1].card;
}

static void card_rules_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    uint8_t stats = 0;
    // Label expressions: A, A|B, A&B, !A over 10,000 nodes, 100 of A and 10 of B.
    CN_CHECK(card_is(root_card(test, ot_scan(test, ot_label(test, 1), 0), &stats), 100, 100, 100) &&
             stats == PLAN_STATS_EXACT);
    plan_ref or_ab = ot_expr(test, PLAN_EXPR_OR, 0, 0, 0, 2, ot_label(test, 1), ot_label(test, 2));
    CN_CHECK(card_is(root_card(test, ot_scan(test, or_ab, 0), nullptr), 110, 100, 110));
    plan_ref and_ab = ot_expr(test, PLAN_EXPR_AND, 0, 0, 0, 2, ot_label(test, 1), ot_label(test, 2));
    CN_CHECK(card_is(root_card(test, ot_scan(test, and_ab, 0), nullptr), 0.1, 0, 10));
    plan_ref not_a = ot_expr(test, PLAN_EXPR_NOT, 0, 0, 0, 1, ot_label(test, 1));
    CN_CHECK(card_is(root_card(test, ot_scan(test, not_a, 0), nullptr), 9900, 9900, 9900));
    // An unknown label counts nothing now.
    plan_ref unknown = ot_expr(test, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, ot_name(test, 1, "Foo"), 0);
    CN_CHECK(card_is(root_card(test, ot_scan(test, unknown, 0), nullptr), 0, 0, 0));
    // Filters: equality 1/sqrt(rows), a range 1/3, and IS NULL and IS NOT NULL from the value count of the property.
    // Each moves into the Scan, whose estimate then uses the exact count and the default.
    plan_ref equal = ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 0);
    CN_CHECK(card_is(root_card(test, ot_filter(test, ot_scan(test, 0, 0), equal), &stats), 100, 0, 10000) &&
             stats == (PLAN_STATS_EXACT | PLAN_STATS_DEFAULT));
    plan_ref less = ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 0);
    plan_ref both = ot_expr(test, PLAN_EXPR_AND, 0, 0, 0, 2, equal, less);
    CN_CHECK(card_is(root_card(test, ot_filter(test, ot_scan(test, 0, 0), both), nullptr), 100.0 / 3, 0, 10000));
    plan_ref prop = ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 0);
    plan_ref is_null = ot_expr(test, PLAN_EXPR_IS_NULL, 0, 0, 0, 1, prop);
    CN_CHECK(card_is(root_card(test, ot_filter(test, ot_scan(test, 0, 0), is_null), &stats), 7500, 0, 10000) &&
             stats == PLAN_STATS_EXACT);
    plan_ref not_null = ot_expr(test, PLAN_EXPR_IS_NULL, 1, 0, 0, 1, prop);
    CN_CHECK(card_is(root_card(test, ot_scan(test, 0, not_null), nullptr), 2500, 0, 10000));
    // Expand: the mean degree is STAT_RELS(t) / STAT_NODES(0) and the max degree is STAT_RELS(t). Both directions give
    // twice that.
    CN_CHECK(card_is(root_card(test, ot_expand(test, ot_scan(test, ot_label(test, 1), 0), 4, PLAN_DIR_OUT, 0), nullptr),
                     200, 0, 2000000));
    CN_CHECK(
        card_is(root_card(test, ot_expand(test, ot_scan(test, ot_label(test, 1), 0), 4, PLAN_DIR_BOTH, 0), nullptr),
                400, 0, 4000000));
    CN_CHECK(card_is(root_card(test, ot_expand(test, ot_scan(test, ot_label(test, 1), 0), 0, PLAN_DIR_OUT, 0), nullptr),
                     500, 0, 5000000));
    // OPTIONAL keeps every input row, and a bound target gives at most the input.
    CN_CHECK(card_is(
        root_card(test, ot_expand(test, ot_scan(test, ot_label(test, 2), 0), 4, PLAN_DIR_OUT, PLAN_PARAM_OPTIONAL),
                  nullptr),
        20, 10, 200000));
    CN_CHECK(card_is(
        root_card(test, ot_expand(test, ot_scan(test, ot_label(test, 1), 0), 4, PLAN_DIR_OUT, PLAN_PARAM_TO_BOUND),
                  nullptr),
        100, 0, 2000000));
    // The pages of a scan follow its rows over the tree's entries per page. A Sort that fits its slabs spills nothing.
    plan_ref out = 0;
    static struct ot_rows rows;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_sort(test, ot_scan(test, ot_label(test, 1), 0)));
    CN_CHECK(ot_compile(test, root, 0, &out, nullptr) == CN_OK && ot_explain(test, out, &rows));
    CN_CHECK(ot_near(rows.row[2].pages, 1) && rows.row[1].temp_bytes == 0);
    // 10,000 rows of 48 bytes are more than the Sort's slabs hold, so all of them go to temp.
    CN_CHECK(10000 * 48 > exec_op_decl_get(PLAN_OP_SORT)->want_slabs * MEM_SLAB_BYTES);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_sort(test, ot_scan(test, 0, 0)));
    CN_CHECK(ot_compile(test, root, 0, &out, nullptr) == CN_OK && ot_explain(test, out, &rows));
    CN_CHECK(ot_near(rows.row[1].temp_bytes, 10000 * 48));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_card_rules)
{
    CN_CHECK(ot_run(card_rules_body));
}

/* Reads every recorded count again until done, and returns the status. */
static cn_status fresh(struct plan_test *test, plan_ref plan, bool *stale)
{
    uint64_t pos = 0;
    *stale = false;
    cn_status status = CN_OK;
    while (status == CN_OK && pos != UINT64_MAX)
        status = opt_fresh_step(&test->arena, plan, (struct txn *)&ot_store, 7, &pos, stale);
    return status;
}

static void fresh_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    ot_count(STAT_NODES, 3, 0, 0);
    plan_ref out = 0;
    bool stale = false;
    // Compiled on an empty label: stale once it holds 1,000 nodes.
    CN_CHECK(ot_compile(test, plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_scan(test, ot_label(test, 3), 0)), 0, &out,
                        nullptr) == CN_OK);
    CN_CHECK(fresh(test, out, &stale) == CN_OK && !stale);
    ot_count(STAT_NODES, 3, 0, 1000);
    CN_CHECK(fresh(test, out, &stale) == CN_OK && stale);
    // Compiled at 1,000: fresh at 3,000, stale at 5,000.
    CN_CHECK(ot_compile(test, plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_scan(test, ot_label(test, 3), 0)), 0, &out,
                        nullptr) == CN_OK);
    ot_count(STAT_NODES, 3, 0, 3000);
    CN_CHECK(fresh(test, out, &stale) == CN_OK && !stale);
    ot_count(STAT_NODES, 3, 0, 5000);
    CN_CHECK(fresh(test, out, &stale) == CN_OK && stale);
    // A read fault is neither fresh nor stale: it gives the error and the position where it stopped.
    ot_count(STAT_NODES, 3, 0, 1000);
    ot_store.fail_call = ot_store.calls + 2;
    ot_store.fail_status = CN_ERR_IO;
    uint64_t pos = 0;
    stale = false;
    CN_CHECK(opt_fresh_step(&test->arena, out, (struct txn *)&ot_store, 7, &pos, &stale) == CN_ERR_IO && !stale &&
             pos == 1);
    // A name unknown at compile time: fresh while it stays unknown, stale once it has an id.
    plan_ref unknown = ot_expr(test, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, ot_name(test, 1, "Foo"), 0);
    CN_CHECK(ot_compile(test, plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_scan(test, unknown, 0)), 0, &out,
                        nullptr) == CN_OK);
    CN_CHECK(fresh(test, out, &stale) == CN_OK && !stale);
    ot_store.known_name = "Foo";
    ot_store.known_kind = 2;
    CN_CHECK(fresh(test, out, &stale) == CN_OK && !stale);
    ot_store.known_kind = 1;
    CN_CHECK(fresh(test, out, &stale) == CN_OK && stale);
    // A failure of its lookup is an error, never fresh.
    ot_store.fail_call = ot_store.calls + 3;
    ot_store.fail_status = CN_ERR_IO;
    CN_CHECK(fresh(test, out, &stale) == CN_ERR_IO && !stale);
    ot_store.fail_call = 0;
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_fresh_counts)
{
    CN_CHECK(opt_count_moved(0, 3) == false && opt_count_moved(0, 4) == true);
    CN_CHECK(opt_count_moved(1000, 3000) == false && opt_count_moved(5000, 1000) == true);
    CN_CHECK(opt_count_moved(INT64_MAX, INT64_MAX) == false && opt_count_moved(-5, 3) == false);
    CN_CHECK(opt_count_moved(0, INT64_MAX) == true);
    CN_CHECK(ot_run(fresh_body));
}

/* A chain of n Filters over a scan. */
static plan_ref filter_chain(struct plan_test *test, uint32_t n)
{
    plan_ref node = ot_scan(test, 0, 0);
    for (uint32_t i = 0; i < n; i++) node = ot_filter(test, node, 0);
    return plan_test_node(test, PLAN_OP_RESULT, 1, 0, node);
}

static void turn_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    // Each node costs two items in each of four walks (itself and its link), and one in the copy, in each rule of the
    // one pass, in the segment collected, the build, the finishing pass and the counts. A few items come once per plan,
    // and all turns but the last are full. No turn ends up holding a pin.
    enum : uint32_t { NODE_ITEMS = 4 * 2 + 1 + OPT_RULES + 4, PLAN_ITEMS = 8 };
    for (uint32_t n = 600; n <= 1200; n += 600) {
        plan_ref out = 0;
        uint32_t turns = 0;
        const uint32_t items = (n + 2) * NODE_ITEMS; // with the Scan and the Result
        CN_CHECK(ot_compile(test, filter_chain(test, n), 0, &out, &turns) == CN_OK && out != 0);
        CN_CHECK(turns >= (items - PLAN_ITEMS) / OPT_TURN_ITEMS && turns <= (items + PLAN_ITEMS) / OPT_TURN_ITEMS + 1);
        plan_arena_unpin_all(&test->arena);
    }
}

CN_TEST(u_opt_turn_bound)
{
    CN_CHECK(ot_run(turn_body));
}

static void big_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    // A 27-hop path and a 60-relation star, planned in bounded turns with at most 8 pins at any time.
    plan_ref node = ot_scan(test, ot_label(test, 1), 0);
    for (uint32_t i = 0; i < 27; i++) node = ot_expand(test, node, 4, PLAN_DIR_OUT, 0);
    plan_ref out = 0;
    CN_CHECK(ot_compile(test, plan_test_node(test, PLAN_OP_RESULT, 1, 0, node), 0, &out, nullptr) == CN_OK && out != 0);
    node = ot_scan(test, ot_label(test, 2), 0);
    for (uint32_t i = 0; i < 60; i++) node = ot_expand(test, node, 4, PLAN_DIR_BOTH, 0);
    CN_CHECK(ot_compile(test, plan_test_node(test, PLAN_OP_RESULT, 1, 0, node), 0, &out, nullptr) == CN_OK && out != 0);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_big_pattern)
{
    CN_CHECK(ot_run(big_body));
}

/* The plan of the sweep: a 12-relation cycle from an indexed equality, a SET of the indexed key, then an optional
 * expansion under Apply, sorted and limited. */
static plan_ref sweep_plan(struct plan_test *test)
{
    plan_ref value = ot_expr(test, PLAN_EXPR_PARAM, 0, 0, 0, 0);
    plan_ref prop = ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 1, ot_expr(test, PLAN_EXPR_COLUMN, 0, 0, 0, 0));
    plan_ref node = ot_filter(test, ot_scan(test, ot_label(test, 3), 0),
                              ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, prop, value));
    for (uint32_t i = 0; i < 11; i++) node = ot_expand_at(test, node, 2 * i, 2 * i + 1, 2 * i + 2, 4, PLAN_DIR_OUT, 0);
    node = ot_expand_at(test, node, 22, 23, 0, 4, PLAN_DIR_OUT, PLAN_PARAM_TO_BOUND);
    node = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, node, PT_WRITE(PROP_KEY, 9));
    plan_ref inner = ot_expand(test, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0), 4, PLAN_DIR_IN, PLAN_PARAM_OPTIONAL);
    struct plan_apply params = {.mark_col = PLAN_COL_NONE};
    if (plan_list_append(&test->arena, &params.arguments, 0) != CN_OK) return 0;
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, node, inner);
    apply = ot_set(test, apply, OT_PARAMS(test, params), PLAN_JOIN_LEFT, 0);
    return plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_limit(test, ot_sort(test, apply), false));
}

/* The counts, and the index on k9 of label 3 that the sweep's Seek uses. */
static void sweep_counts(void)
{
    base_counts();
    ot_count(STAT_NODES, 0, 0, 2000000);
    ot_count(STAT_NODES, 3, 0, 1000000);
    ot_store.indexes[0] = (struct cat_index){.id = 77,
                                             .graph = 7,
                                             .label = 3,
                                             .key_index = 3,
                                             .props = {9},
                                             .index_kind = CAT_INDEX_VALUE,
                                             .element = CAT_ELEM_NODE,
                                             .n_props = 1};
    ot_store.n_indexes = 1;
}

static uint32_t count_rows_op(const struct ot_rows *rows, uint16_t kind)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < rows->n; i++) n += rows->row[i].op == kind;
    return n;
}

static bool same_rows(const struct ot_rows *lhs, const struct ot_rows *rhs)
{
    if (lhs->n != rhs->n) return false;
    for (uint32_t i = 0; i < lhs->n; i++)
        if (lhs->row[i].op != rhs->row[i].op || lhs->row[i].depth != rhs->row[i].depth ||
            lhs->row[i].card.est != rhs->row[i].card.est || lhs->row[i].card.lower != rhs->row[i].card.lower ||
            lhs->row[i].card.upper != rhs->row[i].card.upper || lhs->row[i].pages != rhs->row[i].pages ||
            lhs->row[i].temp_bytes != rhs->row[i].temp_bytes)
            return false;
    return true;
}

/* Compiles the sweep plan with call number k of the store failing with status. k = 0 runs clean. */
static cn_status sweep_once(struct plan_test *test, uint64_t call, cn_status status, struct ot_rows *rows)
{
    plan_ref root = sweep_plan(test), out = 0;
    ot_store.calls = 0;
    ot_store.fail_call = call;
    ot_store.fail_status = status;
    cn_status result = ot_compile(test, root, 0, &out, nullptr);
    ot_store.fail_call = 0;
    if (result == CN_OK && !ot_explain(test, out, rows)) result = CN_ERR_INTERNAL;
    return result;
}

static struct ot_rows sweep_clean;

static void sweep_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    sweep_counts();
    static struct ot_rows clean, rows;
    CN_CHECK(sweep_once(test, 0, CN_OK, &clean) == CN_OK && count_rows_op(&clean, PLAN_OP_SEEK) == 1 &&
             count_rows_op(&clean, PLAN_OP_MULTIWAY_EXPAND) > 0);
    sweep_clean = clean;
    uint64_t calls = ot_store.calls;
    CN_CHECK(calls > 10);
    for (uint64_t call = 1; call <= calls; call++) {
        // The store's error comes out unchanged, and the next compile gives the clean plan.
        CN_CHECK(sweep_once(test, call, CN_ERR_IO, &rows) == CN_ERR_IO);
        CN_CHECK(sweep_once(test, 0, CN_OK, &rows) == CN_OK && same_rows(&rows, &clean));
    }
    plan_arena_unpin_all(&test->arena);
}

/* The compile under a temp limit: CN_ERR_TEMP_FULL wherever the arena meets it, or the clean plan. */
static cn_status sweep_limited;

static void limited_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    sweep_counts();
    static struct ot_rows rows;
    plan_ref root = sweep_plan(test), out = 0;
    sweep_limited = root == 0 ? CN_ERR_TEMP_FULL : ot_compile(test, root, 0, &out, nullptr);
    if (sweep_limited == CN_OK) CN_CHECK(ot_explain(test, out, &rows) && same_rows(&rows, &sweep_clean));
    CN_CHECK(sweep_limited == CN_OK || sweep_limited == CN_ERR_TEMP_FULL);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(f_opt_sweep)
{
    CN_CHECK(ot_run(sweep_body));
    // Arena allocation faults: the limit grows one temp extent at a time until the compile fits. Every run gives its
    // extents back, which ot_run checks.
    sweep_limited = CN_ERR_TEMP_FULL;
    uint32_t extents = 1;
    for (; sweep_limited != CN_OK && extents <= 256; extents++)
        CN_CHECK(ot_run_temp(limited_body, (uint64_t)extents * TMP_EXTENT_BYTES));
    CN_CHECK(sweep_limited == CN_OK && extents > 2);
}

static void no_frame_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    sweep_counts();
    static struct ot_rows clean, rows;
    CN_CHECK(sweep_once(test, 0, CN_OK, &clean) == CN_OK);
    uint64_t calls = ot_store.calls;
    // A step that runs out of frames gives back its pins and resumes from references, with the same plan.
    for (uint64_t call = 1; call <= calls; call++)
        CN_CHECK(sweep_once(test, call, CN_ERR_NO_FRAME, &rows) == CN_OK && same_rows(&rows, &clean));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_no_frame_restart)
{
    CN_CHECK(ot_run(no_frame_body));
}

static void deterministic_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    sweep_counts();
    static struct ot_rows first, again;
    CN_CHECK(sweep_once(test, 0, CN_OK, &first) == CN_OK);
    for (uint32_t i = 0; i < 100; i++)
        CN_CHECK(sweep_once(test, 0, CN_OK, &again) == CN_OK && same_rows(&first, &again));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_plan_deterministic)
{
    CN_CHECK(ot_run(deterministic_body));
}

static _Atomic uint32_t cancel_flag;

static void cancel_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    plan_ref node = ot_scan(test, ot_label(test, 1), 0);
    for (uint32_t i = 0; i < 1000; i++) node = ot_expand(test, node, 4, PLAN_DIR_OUT, 0);
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, node);
    struct opt opt = {0};
    struct opt_env env = {.txn = (struct txn *)&ot_store, .graph = 7, .costs = ot_costs()};
    bool done = false;
    CN_CHECK(opt_open(&opt, &test->arena, root, &env) == CN_OK && opt_step(&opt, &done) == CN_OK && !done);
    test->base.ctx.cancel = &cancel_flag;
    atomic_store(&cancel_flag, 1);
    // Within one turn, never a plan.
    cn_status status = opt_step(&opt, &done);
    CN_CHECK(status == CN_ERR_CANCELLED && !done && opt_result(&opt) == 0);
    opt_close(&opt);
    test->base.ctx.cancel = nullptr;
    atomic_store(&cancel_flag, 0);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_compile_cancel)
{
    CN_CHECK(ot_run(cancel_body));
}

static void kept_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    // ORDER BY n.x keeps its Sort: no order is taken from a property range, which omits nodes without x.
    static const uint16_t sorted[] = {PLAN_OP_RESULT, PLAN_OP_SORT, PLAN_OP_SCAN};
    plan_ref not_null = ot_expr(test, PLAN_EXPR_IS_NULL, 1, 0, 0, 1, ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 0));
    CN_CHECK(compiled_ops(test, plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_sort(test, ot_scan(test, 0, not_null))),
                          0, 3, sorted));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_sort_elim_nulls)
{
    CN_CHECK(ot_run(kept_body));
}

static void unique_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    // DISTINCT n.id is kept with no constraint, and also with a uniqueness constraint that a statement may still break.
    static const uint16_t distinct[] = {PLAN_OP_RESULT, PLAN_OP_DISTINCT, PLAN_OP_SCAN};
    plan_ref keys = 0;
    CN_CHECK(plan_list_append(&test->arena, &keys, ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 0)) == CN_OK);
    plan_ref node = plan_test_node(test, PLAN_OP_DISTINCT, 1, 0, ot_scan(test, ot_label(test, 1), 0));
    node = ot_set(test, node, OT_PARAMS(test, (struct plan_distinct){.keys = keys}), 0, 0);
    CN_CHECK(compiled_ops(test, plan_test_node(test, PLAN_OP_RESULT, 1, 0, node), 0, 3, distinct));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_no_assumed_unique)
{
    CN_CHECK(ot_run(unique_body));
}

static void limit_filter_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    // LIMIT 1 stays above the Filter, the Expand and the Unwind that remove or add rows. The Filter moves into the
    // Scan's predicate, still below the Limit.
    static const uint16_t filtered[] = {PLAN_OP_RESULT, PLAN_OP_LIMIT, PLAN_OP_SCAN};
    plan_ref flag = ot_expr(test, PLAN_EXPR_IS_NULL, 1, 0, 0, 1, ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 0));
    plan_ref root =
        plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_limit(test, ot_filter(test, ot_scan(test, 0, 0), flag), false));
    plan_ref out = 0;
    static struct ot_rows rows;
    struct plan_node node;
    struct plan_scan scan;
    CN_CHECK(ot_compile(test, root, 0, &out, nullptr) == CN_OK && ot_explain(test, out, &rows) &&
             ops_are(&rows, 3, filtered));
    for (uint32_t depth = 0; depth < 3; depth++) {
        CN_CHECK(opt_node_read(&test->arena, out, &node) == CN_OK);
        if (depth < 2) CN_CHECK(plan_list_get(&test->arena, node.children, 0, &out) == CN_OK);
    }
    CN_CHECK(plan_arena_read(&test->arena, node.params, &scan, sizeof scan) == CN_OK && scan.predicate != 0);
    static const uint16_t expanded[] = {PLAN_OP_RESULT, PLAN_OP_LIMIT, PLAN_OP_EXPAND, PLAN_OP_SCAN};
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0,
                          ot_limit(test, ot_expand(test, ot_scan(test, 0, 0), 4, PLAN_DIR_OUT, 0), false));
    CN_CHECK(compiled_ops(test, root, 0, 4, expanded));
    static const uint16_t unwound[] = {PLAN_OP_RESULT, PLAN_OP_LIMIT, PLAN_OP_UNWIND, PLAN_OP_ARGUMENT};
    root = plan_test_node(
        test, PLAN_OP_RESULT, 1, 0,
        ot_limit(test, plan_test_node(test, PLAN_OP_UNWIND, 1, 0, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0)),
                 false));
    CN_CHECK(compiled_ops(test, root, 0, 4, unwound));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_limit_filter)
{
    CN_CHECK(ot_run(limit_filter_body));
}

/* One Seek on index 77 for the equality or IN in pred over a Scan of labels. The label and key may be held by name. */
static bool seeks(struct plan_test *test, plan_ref labels, plan_ref pred)
{
    static struct ot_rows rows;
    plan_ref out = 0,
             root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, ot_filter(test, ot_scan(test, labels, 0), pred));
    return ot_compile(test, root, 0, &out, nullptr) == CN_OK && ot_explain(test, out, &rows) &&
           count_rows_op(&rows, PLAN_OP_SEEK) == 1;
}

static void seek_named_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    sweep_counts();
    ot_count(STAT_NODES, 99, 0, 1000000);
    plan_ref value = ot_expr(test, PLAN_EXPR_PARAM, 0, 0, 0, 0);
    plan_ref column = ot_expr(test, PLAN_EXPR_COLUMN, 0, 0, 0, 0);
    plan_ref prop = ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 1, column);
    // A label that the plan holds by its name, which the dictionary knows (as id 99).
    ot_store.indexes[0].label = 99;
    ot_store.known_name = "Foo";
    ot_store.known_kind = FMT_NAME_LABEL;
    plan_ref named = ot_expr(test, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, ot_name(test, FMT_NAME_LABEL, "Foo"), 0);
    CN_CHECK(seeks(test, named, ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, prop, value)));
    // A key held by its name.
    ot_store.indexes[0].label = 3;
    ot_store.indexes[0].props[0] = 99;
    ot_store.known_kind = FMT_NAME_PROPERTY;
    plan_ref by_name =
        ot_expr(test, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, ot_name(test, FMT_NAME_PROPERTY, "Foo"), 1, column);
    CN_CHECK(seeks(test, ot_label(test, 3), ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, value, by_name)));
    // IN a list of parameters and IN a parameter.
    ot_store.indexes[0].props[0] = 9;
    plan_ref list = ot_expr(test, PLAN_EXPR_LIST, 0, 0, 0, 2, value, ot_expr(test, PLAN_EXPR_PARAM, 0, 1, 0, 0));
    CN_CHECK(seeks(test, ot_label(test, 3), ot_expr(test, PLAN_EXPR_IN, 0, 0, 0, 2, prop, list)));
    CN_CHECK(seeks(test, ot_label(test, 3), ot_expr(test, PLAN_EXPR_IN, 0, 0, 0, 2, prop, value)));
    // A name the dictionary lacks keeps the Scan.
    ot_store.known_name = "Bar";
    CN_CHECK(!seeks(test, ot_label(test, 3), ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, by_name, value)));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_seek_named_in)
{
    CN_CHECK(ot_run(seek_named_body));
}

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

/* OPTIONAL MATCH (a)-[:T4]->(b) WHERE b.p9 = $0 over one column a, as a LEFT Apply whose inner side is the Expand over
 * an Argument, filtered, then projected to its relationship and neighbour. swapped reverses the projection. */
static plan_ref optional_plan(struct plan_test *test, bool swapped, uint8_t null_target)
{
    plan_ref outer = with_columns(test, ot_scan(test, ot_label(test, 1), 0), 1);
    plan_ref inner = with_columns(test, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0), 1);
    inner = with_columns(test, ot_expand_at(test, inner, 0, 1, 2, 4, PLAN_DIR_OUT, 0), 3);
    plan_ref prop = ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 1, col(test, 2));
    plan_ref predicate =
        ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, prop, ot_expr(test, PLAN_EXPR_PARAM, 0, 0, 0, 0));
    inner = with_columns(test, ot_filter(test, inner, predicate), 3);
    plan_ref items = 0;
    if (plan_list_append(&test->arena, &items, col(test, swapped ? 2 : 1)) != CN_OK ||
        plan_list_append(&test->arena, &items, col(test, swapped ? 1 : 2)) != CN_OK)
        return 0;
    plan_ref project = plan_test_node(test, PLAN_OP_PROJECT, 1, 0, inner);
    inner = with_columns(test, ot_set(test, project, OT_PARAMS(test, (struct plan_project){.items = items}), 0, 0), 2);
    struct plan_apply params = {.mark_col = PLAN_COL_NONE};
    if (plan_list_append(&test->arena, &params.arguments, 0) != CN_OK) return 0;
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, outer, inner);
    apply = with_columns(test, ot_set(test, apply, OT_PARAMS(test, params), PLAN_JOIN_LEFT, 0), 3);
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&test->arena, apply, &pinned) != CN_OK) return 0;
    pinned->null_target = null_target;
    plan_node_unpin(&test->arena, apply);
    struct plan_result result = {0};
    for (uint32_t i = 0; i < 3; i++)
        if (plan_list_append(&test->arena, &result.columns, i) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, apply);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 3);
}

/* Whether the compiled plan of a fresh optional_plan keeps its Apply. */
static bool apply_stays(struct plan_test *test, bool swapped, uint32_t flags, uint8_t null_target)
{
    plan_ref out = 0;
    static struct ot_rows rows;
    return ot_compile(test, optional_plan(test, swapped, null_target), flags, &out, nullptr) == CN_OK &&
           ot_explain(test, out, &rows) && count_rows_op(&rows, PLAN_OP_APPLY) == 1;
}

static void optional_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    const struct plan_sem sem = {.missing = PLAN_MISSING_NULL};
    CN_CHECK(plan_sem_set(&test->arena, &sem) == CN_OK);
    static struct ot_rows rows;
    plan_ref out = 0;
    CN_CHECK(ot_compile(test, optional_plan(test, false, PLAN_NULL_IGNORE), 0, &out, nullptr) == CN_OK);
    CN_CHECK(ot_explain(test, out, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_APPLY) == 0 && count_rows_op(&rows, PLAN_OP_ARGUMENT) == 0 &&
             count_rows_op(&rows, PLAN_OP_FILTER) == 0 && count_rows_op(&rows, PLAN_OP_EXPAND) == 1);
    struct plan_node node;
    plan_ref child = 0;
    CN_CHECK(opt_node_read(&test->arena, out, &node) == CN_OK &&
             plan_list_get(&test->arena, node.children, 0, &child) == CN_OK &&
             opt_node_read(&test->arena, child, &node) == CN_OK && node.op == PLAN_OP_EXPAND);
    struct plan_expand params;
    CN_CHECK(plan_arena_read(&test->arena, node.params, &params, sizeof params) == CN_OK);
    CN_CHECK((params.flags & PLAN_PARAM_OPTIONAL) != 0 && params.where != 0);
    CN_CHECK(apply_stays(test, false, OPT_REWRITES_OFF, PLAN_NULL_IGNORE));
    CN_CHECK(apply_stays(test, false, 0, PLAN_NULL_ERROR));
    CN_CHECK(apply_stays(test, true, 0, PLAN_NULL_IGNORE));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_optional_expand)
{
    CN_CHECK(ot_run(optional_body));
}

static uint32_t hash_func(const struct exec_funcs *funcs, const char *name, uint32_t argc)
{
    const struct func_entry *found = nullptr;
    if (exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, argc, &found) != CN_OK)
        return UINT32_MAX;
    return exec_func_id(funcs, found);
}

/* An Aggregate over one column, keyed by it, with one item of func (over that column when argc is 1): two columns. */
static plan_ref hash_agg_node(struct plan_test *test, uint32_t func, uint32_t argc, bool distinct)
{
    struct plan_aggregate params = {0};
    struct plan_agg_item item = {.func = func, .distinct = distinct};
    if ((argc == 1 && plan_list_append(&test->arena, &item.args, col(test, 0)) != CN_OK) ||
        plan_list_append(&test->arena, &params.functions, OT_PARAMS(test, item)) != CN_OK ||
        plan_list_append(&test->arena, &params.keys, col(test, 0)) != CN_OK)
        return 0;
    plan_ref input = with_columns(test, ot_scan(test, 0, 0), 1);
    plan_ref agg = plan_test_node(test, PLAN_OP_AGGREGATE, 1, 0, input);
    return with_columns(test, ot_set(test, agg, OT_PARAMS(test, params), 0, 0), 2);
}

static plan_ref hash_agg_plan(struct plan_test *test, uint32_t func, uint32_t argc, bool distinct)
{
    plan_ref agg = hash_agg_node(test, func, argc, distinct);
    struct plan_result result = {0};
    if (plan_list_append(&test->arena, &result.columns, 0) != CN_OK ||
        plan_list_append(&test->arena, &result.columns, 1) != CN_OK)
        return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, agg);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 2);
}

static plan_ref hash_count_distinct_plan(struct plan_test *test, uint32_t func)
{
    struct plan_aggregate params = {0};
    struct plan_agg_item item = {.func = func, .distinct = 1};
    struct plan_result result = {0};
    if (plan_list_append(&test->arena, &item.args, col(test, 0)) != CN_OK ||
        plan_list_append(&test->arena, &params.functions, OT_PARAMS(test, item)) != CN_OK ||
        plan_list_append(&test->arena, &result.columns, 0) != CN_OK)
        return 0;
    plan_ref input = with_columns(test, ot_scan(test, 0, 0), 1);
    plan_ref agg = plan_test_node(test, PLAN_OP_AGGREGATE, 1, 0, input);
    agg = with_columns(test, ot_set(test, agg, OT_PARAMS(test, params), 0, 0), 1);
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, agg);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 1);
}

static plan_ref hash_distinct_plan(struct plan_test *test)
{
    plan_ref input = with_columns(test, ot_scan(test, 0, 0), 1);
    plan_ref distinct = with_columns(test, plan_test_node(test, PLAN_OP_DISTINCT, 1, 0, input), 1);
    struct plan_result result = {0};
    if (plan_list_append(&test->arena, &result.columns, 0) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, distinct);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 1);
}

/* DISTINCT of one column of hash_agg_node: its key, or its item. */
static plan_ref hash_distinct_groups(struct plan_test *test, uint32_t func, uint64_t returned)
{
    struct plan_project params = {0};
    struct plan_result result = {0};
    if (plan_list_append(&test->arena, &params.items, col(test, returned)) != CN_OK ||
        plan_list_append(&test->arena, &result.columns, 0) != CN_OK)
        return 0;
    plan_ref node = plan_test_node(test, PLAN_OP_PROJECT, 1, 0, hash_agg_node(test, func, 0, false));
    node = with_columns(test, ot_set(test, node, OT_PARAMS(test, params), 0, 0), 1);
    node = with_columns(test, plan_test_node(test, PLAN_OP_DISTINCT, 1, 0, node), 1);
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, node);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 1);
}

/* The Aggregate of hash_agg_node as the inner side of an inner Apply over a Scan. */
static plan_ref hash_apply_plan(struct plan_test *test, uint32_t func)
{
    plan_ref outer = with_columns(test, ot_scan(test, 0, 0), 1);
    plan_ref inner = hash_agg_node(test, func, 0, false);
    struct plan_apply params = {.mark_col = PLAN_COL_NONE};
    if (plan_list_append(&test->arena, &params.arguments, 0) != CN_OK) return 0;
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, outer, inner);
    apply = with_columns(test, ot_set(test, apply, OT_PARAMS(test, params), PLAN_JOIN_INNER, 0), 3);
    struct plan_result result = {0};
    for (uint32_t i = 0; i < 3; i++)
        if (plan_list_append(&test->arena, &result.columns, i) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, apply);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 3);
}

/* ot_compile with the statement's function registry, which the hash rewrite reads. */
static cn_status hash_compile(struct plan_test *test, const struct exec_funcs *funcs, plan_ref root, uint32_t flags,
                              plan_ref *out)
{
    struct opt opt = {0};
    struct opt_env env = {.txn = (struct txn *)&ot_store,
                          .run = &test->base.ctx,
                          .graph = 7,
                          .costs = ot_costs(),
                          .flags = flags,
                          .funcs = funcs};
    *out = 0;
    cn_status status = opt_open(&opt, &test->arena, root, &env);
    bool done = false;
    while (status == CN_OK && !done) {
        status = opt_step(&opt, &done);
        const struct plan_arena_state *st = plan_state(&test->arena);
        for (uint32_t i = 0; i < PLAN_PIN_MAX; i++)
            if (st->pin_count[i] != 0) status = CN_ERR_INTERNAL;
    }
    if (status == CN_OK) *out = opt_result(&opt);
    opt_close(&opt);
    return status;
}

static bool hash_rows(struct plan_test *test, const struct exec_funcs *funcs, plan_ref root, uint32_t flags,
                      struct ot_rows *rows)
{
    plan_ref out = 0;
    return hash_compile(test, funcs, root, flags, &out) == CN_OK && ot_explain(test, out, rows);
}

static void hash_group_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    ot_count(STAT_NODES, 0, 0, 1000);
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static struct ot_rows rows;
    const uint32_t count_id = hash_func(funcs, "count", 0), min_id = hash_func(funcs, "min", 1);
    const uint32_t collect_id = hash_func(funcs, "collect", 1);
    CN_CHECK(hash_rows(test, funcs, hash_agg_plan(test, count_id, 0, false), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_AGG) == 1 && count_rows_op(&rows, PLAN_OP_AGGREGATE) == 1 &&
             count_rows_op(&rows, PLAN_OP_SORT) == 0 && count_rows_op(&rows, PLAN_OP_AGG_FANOUT) == 0);
    CN_CHECK(hash_rows(test, funcs, hash_agg_plan(test, count_id, 0, false), OPT_REWRITES_OFF, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_SORT) == 1 && count_rows_op(&rows, PLAN_OP_AGG_FANOUT) == 1 &&
             count_rows_op(&rows, PLAN_OP_HASH_AGG) == 0);
    CN_CHECK(hash_rows(test, funcs, hash_agg_plan(test, count_id, 0, true), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_AGG) == 0 && count_rows_op(&rows, PLAN_OP_SORT) == 1 &&
             count_rows_op(&rows, PLAN_OP_AGG_FANOUT) == 1);
    CN_CHECK(hash_rows(test, funcs, hash_agg_plan(test, min_id, 1, false), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_AGG) == 1 && count_rows_op(&rows, PLAN_OP_SORT) == 0);
    CN_CHECK(hash_rows(test, funcs, hash_agg_plan(test, min_id, 1, true), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_AGG) == 1 && count_rows_op(&rows, PLAN_OP_SORT) == 0);
    CN_CHECK(hash_rows(test, funcs, hash_agg_plan(test, collect_id, 1, false), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_AGG) == 0 && count_rows_op(&rows, PLAN_OP_SORT) == 1);
    CN_CHECK(hash_rows(test, funcs, hash_distinct_plan(test), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_DISTINCT) == 1 && count_rows_op(&rows, PLAN_OP_DISTINCT) == 0);
    CN_CHECK(hash_rows(test, funcs, hash_distinct_plan(test), OPT_REWRITES_OFF, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_DISTINCT) == 1 && count_rows_op(&rows, PLAN_OP_HASH_DISTINCT) == 0);
    CN_CHECK(hash_rows(test, funcs, hash_count_distinct_plan(test, hash_func(funcs, "count", 1)), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_DISTINCT) == 1 && count_rows_op(&rows, PLAN_OP_AGGREGATE) == 1 &&
             count_rows_op(&rows, PLAN_OP_SORT) == 0 && count_rows_op(&rows, PLAN_OP_AGG_FANOUT) == 0);
    // Groups differ by their key, not by their count.
    CN_CHECK(hash_rows(test, funcs, hash_distinct_groups(test, count_id, 0), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_DISTINCT) == 0 && count_rows_op(&rows, PLAN_OP_DISTINCT) == 0);
    CN_CHECK(hash_rows(test, funcs, hash_distinct_groups(test, count_id, 1), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_DISTINCT) + count_rows_op(&rows, PLAN_OP_DISTINCT) == 1);
    CN_CHECK(hash_rows(test, funcs, hash_apply_plan(test, count_id), 0, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_APPLY) == 1 && count_rows_op(&rows, PLAN_OP_HASH_AGG) == 0 &&
             count_rows_op(&rows, PLAN_OP_SORT) == 1);
    if (funcs != nullptr) exec_funcs_close(funcs);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_hash_group)
{
    CN_CHECK(ot_run(hash_group_body));
}

/* The first node of kind under ref in preorder, copied to out. 0 when there is none. */
static plan_ref join_find(struct plan_test *test, plan_ref ref, uint16_t kind, struct plan_node *out)
{
    struct plan_node node;
    if (ref == 0 || opt_node_read(&test->arena, ref, &node) != CN_OK) return 0;
    if (node.op == kind) {
        *out = node;
        return ref;
    }
    for (uint32_t i = 0; i < node.child_count; i++) {
        plan_ref child = 0;
        if (plan_list_get(&test->arena, node.children, i, &child) != CN_OK) return 0;
        const plan_ref found = join_find(test, child, kind, out);
        if (found != 0) return found;
    }
    return 0;
}

static void sort_input_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    for (uint32_t key = 0; key < 2; key++) {
        plan_ref input = with_columns(test, ot_scan(test, ot_label(test, 1), 0), 1);
        struct plan_project lower = {.keep_input = 1}, upper = {0};
        struct plan_sort_key spec = {.expr = col(test, key)};
        struct plan_sort order = {0};
        struct plan_result result = {0};
        CN_CHECK(plan_list_append(&test->arena, &lower.items, col(test, 0)) == CN_OK);
        CN_CHECK(plan_list_append(&test->arena, &order.keys, OT_PARAMS(test, spec)) == CN_OK);
        CN_CHECK(plan_list_append(&test->arena, &upper.items, col(test, 1)) == CN_OK);
        CN_CHECK(plan_list_append(&test->arena, &result.columns, 0) == CN_OK);
        plan_ref node = plan_test_node(test, PLAN_OP_PROJECT, 1, 0, input);
        node = with_columns(test, ot_set(test, node, OT_PARAMS(test, lower), 0, 0), 2);
        node = plan_test_node(test, PLAN_OP_SORT, 1, 0, node);
        node = with_columns(test, ot_set(test, node, OT_PARAMS(test, order), 0, 0), 2);
        node = plan_test_node(test, PLAN_OP_PROJECT, 1, 0, node);
        node = with_columns(test, ot_set(test, node, OT_PARAMS(test, upper), 0, 0), 1);
        node = plan_test_node(test, PLAN_OP_RESULT, 1, 0, node);
        node = with_columns(test, ot_set(test, node, OT_PARAMS(test, result), 0, 0), 1);
        plan_ref out = 0, ref = 0;
        uint64_t width = 0;
        struct plan_node sort;
        struct plan_expr expr;
        CN_CHECK(ot_compile(test, node, 0, &out, nullptr) == CN_OK);
        CN_CHECK(join_find(test, out, PLAN_OP_SORT, &sort) != 0);
        CN_CHECK(plan_list_count(&test->arena, sort.columns, &width) == CN_OK && width == 2 - key);
        CN_CHECK(plan_arena_read(&test->arena, sort.params, &order, sizeof order) == CN_OK &&
                 plan_list_get(&test->arena, order.keys, 0, &ref) == CN_OK &&
                 plan_arena_read(&test->arena, ref, &spec, sizeof spec) == CN_OK &&
                 plan_arena_read(&test->arena, spec.expr, &expr, sizeof expr) == CN_OK && expr.arg == 0);
    }
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_sort_input)
{
    CN_CHECK(ot_run(sort_input_body));
}

/* The node columns of a scan or a filter: n of them, from group on, as the lowering gives them. */
static plan_ref join_columns(struct plan_test *test, plan_ref node, uint32_t n, uint32_t group)
{
    plan_ref columns = 0;
    for (uint32_t col = 0; col < n; col++) {
        const struct plan_column column = {
            .type = {.tags = 1u << FMT_TAG_NODE}, .group = col < group ? 0 : group, .kind = PLAN_COL_NODE};
        if (plan_list_append(&test->arena, &columns, OT_PARAMS(test, column)) != CN_OK) return 0;
    }
    struct plan_node *pinned = nullptr;
    if (node == 0 || plan_node_pin(&test->arena, node, &pinned) != CN_OK) return 0;
    pinned->columns = columns;
    plan_node_unpin(&test->arena, node);
    return node;
}

/* PROP(key) of the node in column index, of any type. */
static plan_ref join_prop(struct plan_test *test, uint64_t key, uint64_t index)
{
    void *bytes = nullptr;
    plan_ref ref = ot_expr(test, PLAN_EXPR_PROP, 0, key, 0, 1, col(test, index));
    if (ref == 0 || plan_arena_pin(&test->arena, ref, &bytes) != CN_OK) return 0;
    ((struct plan_expr *)bytes)->type.tags = UINT32_MAX;
    plan_arena_unpin(&test->arena, ref);
    return ref;
}

/* id(column index). */
static plan_ref join_id(struct plan_test *test, uint32_t func, uint64_t index)
{
    return ot_expr(test, PLAN_EXPR_CALL, 0, func, 0, 1, col(test, index));
}

/* MATCH (a:1), (b:2) WHERE a.p9 = b.p9 AND id(a) < id(b), lowered as equi_join_body lowers its pattern. The keyed
 * HashJoin takes the Filter's predicate, so no Filter is left above it. With rewrites off there is no HashJoin, and the
 * Filter and the two Scans stay. */
static void join_filter_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    base_counts();
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    const uint32_t id_func = hash_func(funcs, "id", 1);
    CN_CHECK(id_func != UINT32_MAX);
    for (uint32_t off = 0; off < 2; off++) {
        plan_ref inner = join_columns(test, ot_scan(test, ot_label(test, 1), 0), 1, 0);
        plan_ref outer = plan_test_node(test, PLAN_OP_SCAN, 1, 1, inner, PT_READ(NODE_EXISTENCE, PLAN_ID_ANY));
        outer = ot_set(
            test, outer,
            OT_PARAMS(test,
                      (struct plan_scan){.element = PLAN_ELEMENT_NODE, .labels = ot_label(test, 2), .out_col = 1}),
            0, 0);
        outer = join_columns(test, outer, 2, 1);
        plan_ref equal_props =
            ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, join_prop(test, 9, 0), join_prop(test, 9, 1));
        plan_ref less = ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, join_id(test, id_func, 0),
                                join_id(test, id_func, 1));
        plan_ref both = ot_expr(test, PLAN_EXPR_AND, 0, 0, 0, 2, equal_props, less);
        plan_ref filter = join_columns(test, ot_filter(test, outer, both), 2, 1);
        static struct ot_rows rows;
        plan_ref out = 0;
        struct plan_node join;
        struct plan_join params;
        CN_CHECK(hash_compile(test, funcs, plan_test_node(test, PLAN_OP_RESULT, 1, 0, filter),
                              off == 0 ? 0 : OPT_REWRITES_OFF, &out) == CN_OK);
        CN_CHECK(ot_explain(test, out, &rows));
        if (off == 1) {
            CN_CHECK(count_rows_op(&rows, PLAN_OP_HASH_JOIN) == 0 && count_rows_op(&rows, PLAN_OP_FILTER) >= 1 &&
                     count_rows_op(&rows, PLAN_OP_SCAN) == 2);
            continue;
        }
        CN_CHECK(join_find(test, out, PLAN_OP_HASH_JOIN, &join) != 0 && join.join_kind == PLAN_JOIN_INNER);
        CN_CHECK(plan_arena_read(&test->arena, join.params, &params, sizeof params) == CN_OK && params.predicate != 0);
        CN_CHECK(count_rows_op(&rows, PLAN_OP_FILTER) == 0);
    }
    if (funcs != nullptr) exec_funcs_close(funcs);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_join_filter)
{
    CN_CHECK(ot_run(join_filter_body));
}

/* HAS_LABELS(COLUMN 2, LABEL 5), the test on the to column of an Expand. */
static plan_ref far_label_test(struct plan_test *test)
{
    return ot_expr(test, PLAN_EXPR_HAS_LABELS, 0, 0, 0, 2, col(test, 2), ot_label(test, 5));
}

/* Scan of label 1 -> Expand of type 4 to column 2 -> Filter(predicate) -> Result over the three columns. */
static plan_ref far_label_plan(struct plan_test *test, plan_ref predicate)
{
    plan_ref scan = with_columns(test, ot_scan(test, ot_label(test, 1), 0), 1);
    plan_ref expand = with_columns(test, ot_expand_at(test, scan, 0, 1, 2, 4, PLAN_DIR_OUT, 0), 3);
    plan_ref filter = with_columns(test, ot_filter(test, expand, predicate), 3);
    struct plan_result result = {0};
    for (uint32_t i = 0; i < 3; i++)
        if (plan_list_append(&test->arena, &result.columns, i) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, filter);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 3);
}

/* The first Expand down the first children from ref, with its parameters. False when there is none. */
static bool far_first_expand(struct plan_test *test, plan_ref ref, struct plan_expand *params)
{
    struct plan_node node;
    while (ref != 0 && opt_node_read(&test->arena, ref, &node) == CN_OK) {
        if (node.op == PLAN_OP_EXPAND)
            return plan_arena_read(&test->arena, node.params, params, sizeof *params) == CN_OK;
        if (node.child_count == 0 || plan_list_get(&test->arena, node.children, 0, &ref) != CN_OK) return false;
    }
    return false;
}

static void far_label_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    ot_count(STAT_NODES, 0, 0, 2000000);
    ot_count(STAT_NODES, 1, 0, 10);
    ot_count(STAT_NODES, 5, 0, 1000000);
    static struct ot_rows rows;
    plan_ref out = 0;
    struct plan_expand params;
    CN_CHECK(ot_compile(test, far_label_plan(test, far_label_test(test)), 0, &out, nullptr) == CN_OK);
    CN_CHECK(ot_explain(test, out, &rows) && count_rows_op(&rows, PLAN_OP_FILTER) == 0);
    CN_CHECK(far_first_expand(test, out, &params) && params.far_label != 0 &&
             (params.flags & PLAN_PARAM_FAR_CACHE) != 0);
    CN_CHECK(params.flags & PLAN_PARAM_ADJACENCY);
    CN_CHECK(ot_compile(test, far_label_plan(test, far_label_test(test)), OPT_REWRITES_OFF, &out, nullptr) == CN_OK);
    CN_CHECK(ot_explain(test, out, &rows) && count_rows_op(&rows, PLAN_OP_FILTER) == 1);
    CN_CHECK(far_first_expand(test, out, &params) && params.far_label == 0);
    plan_ref compare =
        ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 1, col(test, 2)),
                ot_expr(test, PLAN_EXPR_PARAM, 0, 0, 0, 0));
    plan_ref both = ot_expr(test, PLAN_EXPR_AND, 0, 0, 0, 2, far_label_test(test), compare);
    CN_CHECK(ot_compile(test, far_label_plan(test, both), 0, &out, nullptr) == CN_OK);
    CN_CHECK(ot_explain(test, out, &rows) && count_rows_op(&rows, PLAN_OP_FILTER) == 1);
    CN_CHECK(far_first_expand(test, out, &params) && params.far_label != 0);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_far_label)
{
    CN_CHECK(ot_run(far_label_body));
}

/* The Filters of a plan without branches above its Expand and below it, hints apart. */
struct filter_places {
    uint32_t above, below, hints_above, hints_below;
};

static bool filters_placed(struct plan_test *test, plan_ref predicate, struct filter_places *out)
{
    struct plan_node node;
    plan_ref ref = 0;
    bool expanded = false;
    *out = (struct filter_places){0};
    if (ot_compile(test, far_label_plan(test, predicate), 0, &ref, nullptr) != CN_OK) return false;
    for (;;) {
        if (opt_node_read(&test->arena, ref, &node) != CN_OK) return false;
        expanded = expanded || node.op == PLAN_OP_EXPAND;
        if (node.op == PLAN_OP_FILTER) {
            struct plan_filter filter;
            if (plan_arena_read(&test->arena, node.params, &filter, sizeof filter) != CN_OK) return false;
            if (filter.hint)
                (*(expanded ? &out->hints_below : &out->hints_above))++;
            else
                (*(expanded ? &out->below : &out->above))++;
        }
        if (node.child_count == 0) return expanded;
        if (plan_list_get(&test->arena, node.children, 0, &ref) != CN_OK) return false;
    }
}

static void pushdown_error_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    ot_count(STAT_NODES, 0, 0, 2000000);
    ot_count(STAT_NODES, 1, 0, 10);
    struct filter_places places;
    const plan_ref value = ot_expr(test, PLAN_EXPR_PARAM, 0, 0, 0, 0);
    const plan_ref prop = ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 1, col(test, 0));
    // A division can fail on a row that has no relationship: below the Expand it is only a hint.
    const plan_ref ratio = ot_expr(test, PLAN_EXPR_ARITH, PLAN_ARITH_DIV, 0, 0, 2, value, prop);
    CN_CHECK(filters_placed(test, ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2, ratio, value), &places));
    CN_CHECK(places.above == 1 && places.below == 0 && places.hints_above == 0 && places.hints_below == 1);
    // A comparison cannot fail: nothing of it is left above the Expand.
    CN_CHECK(filters_placed(test, ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2, prop, value), &places));
    CN_CHECK(places.above == 0 && places.hints_above == 0 && places.hints_below == 0);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_pushdown_error)
{
    CN_CHECK(ot_run(pushdown_error_body));
}

static plan_ref count_columns(struct plan_test *test, plan_ref node, uint32_t n)
{
    plan_ref columns = 0;
    for (uint32_t col = 0; col < n; col++) {
        const bool rel = col % 2 == 1;
        const struct plan_column column = {.type = {.tags = rel ? 1u << FMT_TAG_RELATIONSHIP : 1u << FMT_TAG_NODE},
                                           .kind = rel ? PLAN_COL_RELATIONSHIP : PLAN_COL_NODE};
        if (plan_list_append(&test->arena, &columns, OT_PARAMS(test, column)) != CN_OK) return 0;
    }
    struct plan_node *pinned = nullptr;
    if (node == 0 || plan_node_pin(&test->arena, node, &pinned) != CN_OK) return 0;
    pinned->columns = columns;
    plan_node_unpin(&test->arena, node);
    return node;
}

static plan_ref count_input(struct plan_test *test)
{
    plan_ref scan = count_columns(test, ot_scan(test, ot_label(test, 1), 0), 1);
    return count_columns(test, ot_expand_at(test, scan, 0, 1, 2, 4, PLAN_DIR_OUT, 0), 3);
}

static plan_ref count_unique_input(struct plan_test *test, uint8_t direction, uint64_t type)
{
    plan_ref scan = count_columns(test, ot_scan(test, 0, 0), 1);
    plan_ref first = count_columns(test, ot_expand_at(test, scan, 0, 1, 2, type, direction, 0), 3);
    plan_ref second = count_columns(test, ot_expand_at(test, first, 2, 3, 4, type, direction, 0), 5);
    struct plan_unique_rels params = {0};
    if (plan_list_append(&test->arena, &params.columns, 1) != CN_OK ||
        plan_list_append(&test->arena, &params.columns, 3) != CN_OK)
        return 0;
    plan_ref unique = plan_test_node(test, PLAN_OP_UNIQUE_RELS, 1, 0, second);
    return count_columns(test, ot_set(test, unique, OT_PARAMS(test, params), 0, 0), 5);
}

static plan_ref count_agg(struct plan_test *test, plan_ref below, uint32_t n, const uint32_t *funcs, plan_ref arg,
                          bool keyed)
{
    struct plan_aggregate params = {0};
    const uint32_t width = n + (keyed ? 1u : 0u);
    for (uint32_t i = 0; i < n; i++) {
        struct plan_agg_item item = {.func = funcs[i]};
        if ((arg != 0 && plan_list_append(&test->arena, &item.args, arg) != CN_OK) ||
            plan_list_append(&test->arena, &params.functions, OT_PARAMS(test, item)) != CN_OK)
            return 0;
    }
    if (keyed && plan_list_append(&test->arena, &params.keys, col(test, 0)) != CN_OK) return 0;
    plan_ref agg = plan_test_node(test, PLAN_OP_AGGREGATE, 1, 0, below);
    agg = with_columns(test, ot_set(test, agg, OT_PARAMS(test, params), 0, 0), width);
    struct plan_result result = {0};
    for (uint32_t i = 0; i < width; i++)
        if (plan_list_append(&test->arena, &result.columns, i) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, agg);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), width);
}

static uint64_t list_len(struct plan_test *test, plan_ref list)
{
    uint64_t n = 0;
    return plan_list_count(&test->arena, list, &n) == CN_OK ? n : UINT64_MAX;
}

static bool agg_item(struct plan_test *test, plan_ref ref, uint64_t index, struct plan_agg_item *item)
{
    struct plan_node node;
    struct plan_aggregate agg;
    plan_ref item_ref = 0;
    if (join_find(test, ref, PLAN_OP_AGGREGATE, &node) == 0) return false;
    return plan_arena_read(&test->arena, node.params, &agg, sizeof agg) == CN_OK &&
           plan_list_get(&test->arena, agg.functions, index, &item_ref) == CN_OK &&
           plan_arena_read(&test->arena, item_ref, item, sizeof *item) == CN_OK;
}

static uint32_t counted_expands(struct plan_test *test, plan_ref ref)
{
    struct plan_node node;
    struct plan_expand params;
    uint32_t n = 0;
    if (opt_node_read(&test->arena, ref, &node) != CN_OK) return 0;
    if ((node.op == PLAN_OP_EXPAND || node.op == PLAN_OP_EXPAND_INTO) &&
        plan_arena_read(&test->arena, node.params, &params, sizeof params) == CN_OK &&
        (params.flags & PLAN_PARAM_COUNT) != 0)
        n = 1;
    for (uint32_t i = 0; i < node.child_count; i++) {
        plan_ref child = 0;
        if (plan_list_get(&test->arena, node.children, i, &child) == CN_OK) n += counted_expands(test, child);
    }
    return n;
}

static bool count_compile(struct plan_test *test, const struct exec_funcs *funcs, plan_ref root, uint32_t flags,
                          plan_ref *out, struct ot_rows *rows)
{
    return hash_compile(test, funcs, root, flags, out) == CN_OK && ot_explain(test, *out, rows);
}

static void count_rows_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    const uint32_t count_id = hash_func(funcs, "count", 0), min_id = hash_func(funcs, "min", 1),
                   sum_id = hash_func(funcs, "sum", 1), row_id = exec_func_id(funcs, exec_agg_row_sum());
    CN_CHECK(count_id != UINT32_MAX && min_id != UINT32_MAX && sum_id != UINT32_MAX);
    const uint32_t count_star[] = {count_id}, min_of[] = {min_id}, sum_of[] = {sum_id},
                   two_stars[] = {count_id, count_id};
    static struct ot_rows rows;
    plan_ref out = 0;
    struct plan_node expand;
    struct plan_expand params;
    struct plan_agg_item item;
    struct plan_aggregate kept;
    plan_ref item_ref = 0;

    CN_CHECK(count_compile(test, funcs, count_agg(test, count_input(test), 1, count_star, 0, false), 0, &out, &rows));
    CN_CHECK(join_find(test, out, PLAN_OP_EXPAND, &expand) != 0 &&
             plan_arena_read(&test->arena, expand.params, &params, sizeof params) == CN_OK);
    CN_CHECK((params.flags & PLAN_PARAM_COUNT) != 0 && params.to_col == 0 && params.rel_col == PLAN_COL_NONE);
    CN_CHECK(list_len(test, expand.columns) == 1);
    CN_CHECK(agg_item(test, out, 0, &item) && item.func == row_id && list_len(test, item.args) == 1);
    CN_CHECK(count_compile(test, funcs, count_agg(test, count_input(test), 1, count_star, 0, false), OPT_REWRITES_OFF,
                           &out, &rows));
    CN_CHECK(counted_expands(test, out) == 0 && agg_item(test, out, 0, &item) && item.func == count_id);

    CN_CHECK(count_compile(test, funcs, count_agg(test, count_input(test), 1, count_star, col(test, 2), false), 0, &out,
                           &rows));
    CN_CHECK(counted_expands(test, out) == 1 && agg_item(test, out, 0, &item) && item.func == row_id);
    CN_CHECK(count_compile(test, funcs, count_agg(test, count_input(test), 1, count_star, col(test, 0), false), 0, &out,
                           &rows));
    CN_CHECK(counted_expands(test, out) == 0);

    CN_CHECK(
        count_compile(test, funcs, count_agg(test, count_input(test), 1, min_of, col(test, 2), false), 0, &out, &rows));
    CN_CHECK(counted_expands(test, out) == 0 && agg_item(test, out, 0, &item) && item.func == min_id);
    CN_CHECK(
        count_compile(test, funcs, count_agg(test, count_input(test), 1, sum_of, col(test, 2), false), 0, &out, &rows));
    CN_CHECK(counted_expands(test, out) == 0 && agg_item(test, out, 0, &item) && item.func == sum_id);
    for (uint8_t i = 1; i <= 2; i++) {
        const uint8_t bytes[9] = {FMT_TAG_INTEGER, i};
        plan_ref num = ot_expr(test, PLAN_EXPR_CONST, 0, ot_record(test, bytes, sizeof bytes), sizeof bytes, 0);
        CN_CHECK(count_compile(test, funcs, count_agg(test, count_input(test), 1, sum_of, num, false), 0, &out, &rows));
        CN_CHECK(counted_expands(test, out) == (i == 1));
    }

    CN_CHECK(count_compile(test, funcs, count_agg(test, count_input(test), 2, two_stars, 0, false), 0, &out, &rows));
    CN_CHECK(counted_expands(test, out) == 1 && agg_item(test, out, 0, &item) && item.func == row_id &&
             agg_item(test, out, 1, &item) && item.func == row_id);

    CN_CHECK(count_compile(test, funcs,
                           count_agg(test, count_unique_input(test, PLAN_DIR_BOTH, 0), 1, count_star, 0, false), 0,
                           &out, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_UNIQUE_RELS) == 0 && counted_expands(test, out) == 1);
    CN_CHECK(join_find(test, out, PLAN_OP_EXPAND, &expand) != 0 &&
             plan_arena_read(&test->arena, expand.params, &params, sizeof params) == CN_OK);
    CN_CHECK((params.flags & PLAN_PARAM_COUNT) != 0 && list_len(test, params.unique) == 1);
    plan_ref unique_col = 0;
    CN_CHECK(plan_list_get(&test->arena, params.unique, 0, &unique_col) == CN_OK && unique_col == 1);

    plan_ref path = count_unique_input(test, PLAN_DIR_OUT, 4);
    CN_CHECK(count_compile(test, funcs, count_agg(test, path, 1, count_star, 0, false), 0, &out, &rows));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_EXPAND) == 1 && join_find(test, out, PLAN_OP_EXPAND, &expand) != 0 &&
             plan_arena_read(&test->arena, expand.params, &params, sizeof params) == CN_OK &&
             (params.flags & PLAN_PARAM_COUNT_PAIR) && params.from_col == 0);

    CN_CHECK(count_compile(test, funcs, count_agg(test, count_input(test), 1, count_star, 0, true), 0, &out, &rows));
    CN_CHECK(counted_expands(test, out) == 1 && join_find(test, out, PLAN_OP_EXPAND, &expand) != 0 &&
             plan_arena_read(&test->arena, expand.params, &params, sizeof params) == CN_OK);
    CN_CHECK(params.count_of == PLAN_COUNT_PER_ROW && params.to_col == 1 && list_len(test, expand.columns) == 2);
    CN_CHECK(join_find(test, out, PLAN_OP_HASH_AGG, &expand) != 0 &&
             plan_arena_read(&test->arena, expand.params, &kept, sizeof kept) == CN_OK &&
             plan_list_get(&test->arena, kept.functions, 0, &item_ref) == CN_OK &&
             plan_arena_read(&test->arena, item_ref, &item, sizeof item) == CN_OK && item.func == row_id);
    // One with a sum or a minimum keeps its rows.
    CN_CHECK(
        count_compile(test, funcs, count_agg(test, count_input(test), 1, min_of, col(test, 2), true), 0, &out, &rows));
    CN_CHECK(counted_expands(test, out) == 0);

    if (funcs != nullptr) exec_funcs_close(funcs);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_count_rows)
{
    CN_CHECK(ot_run(count_rows_body));
}

/* (a:L1)-[:T4]->(b)-[r:T4]->(c) WHERE r.p9 = $0: with an index on p9 of T4 the pattern starts from r and needs no Scan;
 * walked in both directions it keeps one. */
static void rel_start_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    ot_count(STAT_NODES, 1, 0, 1000000);
    ot_count(STAT_RELS, 4, 0, 1000000);
    ot_store.indexes[0] = (struct cat_index){.id = 77,
                                             .graph = 7,
                                             .label = 4,
                                             .key_index = 3,
                                             .props = {9},
                                             .index_kind = CAT_INDEX_VALUE,
                                             .element = CAT_ELEM_REL,
                                             .n_props = 1};
    ot_store.n_indexes = 1;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const uint8_t directions[] = {PLAN_DIR_OUT, PLAN_DIR_IN, PLAN_DIR_BOTH};
    for (uint32_t i = 0; i < 3; i++) {
        static struct ot_rows rows;
        const uint32_t seeks = directions[i] == PLAN_DIR_BOTH ? 0 : 1;
        plan_ref node = count_columns(test, ot_expand_at(test, count_input(test), 2, 3, 4, 4, directions[i], 0), 5);
        plan_ref value = ot_expr(test, PLAN_EXPR_PARAM, 0, 0, 0, 0);
        plan_ref prop = ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 1, col(test, 3));
        plan_ref same = ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, prop, value);
        node = count_columns(test, ot_filter(test, node, same), 5);
        struct plan_result result = {0};
        for (uint32_t at = 0; at < 5; at++) CN_CHECK(plan_list_append(&test->arena, &result.columns, at) == CN_OK);
        plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, node);
        root = count_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), 5);
        CN_CHECK(hash_rows(test, funcs, root, 0, &rows));
        CN_CHECK(count_rows_op(&rows, PLAN_OP_SEEK) == seeks && count_rows_op(&rows, PLAN_OP_SCAN) == 1 - seeks &&
                 count_rows_op(&rows, PLAN_OP_EXPAND) == 2 - seeks);
    }
    if (funcs != nullptr) exec_funcs_close(funcs);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_rel_start)
{
    CN_CHECK(ot_run(rel_start_body));
}

static bool scan_of(struct plan_test *test, plan_ref ref, struct plan_node *node, struct plan_scan *params)
{
    return join_find(test, ref, PLAN_OP_SCAN, node) != 0 &&
           plan_arena_read(&test->arena, node->params, params, sizeof *params) == CN_OK;
}

static plan_ref labelled_scan(struct plan_test *test)
{
    return count_columns(test, ot_scan(test, ot_label(test, 1), 0), 1);
}

static void count_scan_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    const uint32_t count_id = hash_func(funcs, "count", 0), min_id = hash_func(funcs, "min", 1),
                   row_id = exec_func_id(funcs, exec_agg_row_sum());
    CN_CHECK(count_id != UINT32_MAX && min_id != UINT32_MAX);
    const uint32_t count_star[] = {count_id}, min_of[] = {min_id};
    static struct ot_rows rows;
    plan_ref out = 0;
    struct plan_node scan;
    struct plan_scan params;
    struct plan_agg_item item;

    plan_ref all = count_columns(test, ot_scan(test, 0, 0), 1);
    plan_ref edges = count_columns(test, ot_expand_at(test, all, 0, 1, 2, 4, PLAN_DIR_IN, 0), 3);
    CN_CHECK(count_compile(test, funcs, count_agg(test, edges, 1, count_star, 0, false), 0, &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 1 && params.element == PLAN_ELEMENT_RELATIONSHIP &&
             params.labels != 0);

    CN_CHECK(count_compile(test, funcs, count_agg(test, labelled_scan(test), 1, count_star, 0, false), 0, &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 1 && params.out_col == 0);
    CN_CHECK(list_len(test, scan.columns) == 1);
    CN_CHECK(agg_item(test, out, 0, &item) && item.func == row_id && list_len(test, item.args) == 1);
    CN_CHECK(count_compile(test, funcs, count_agg(test, labelled_scan(test), 1, count_star, 0, false), OPT_REWRITES_OFF,
                           &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 0);
    CN_CHECK(agg_item(test, out, 0, &item) && item.func == count_id);

    CN_CHECK(count_compile(test, funcs, count_agg(test, labelled_scan(test), 1, count_star, col(test, 0), false), 0,
                           &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 1 && agg_item(test, out, 0, &item) &&
             item.func == row_id);

    plan_ref every = count_columns(test, ot_scan(test, 0, 0), 1);
    CN_CHECK(count_compile(test, funcs, count_agg(test, every, 1, count_star, 0, false), 0, &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 1 && agg_item(test, out, 0, &item) &&
             item.func == row_id);

    CN_CHECK(count_compile(test, funcs, count_agg(test, labelled_scan(test), 1, min_of, col(test, 0), false), 0, &out,
                           &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 0 && agg_item(test, out, 0, &item) &&
             item.func == min_id);

    CN_CHECK(count_compile(test, funcs, count_agg(test, labelled_scan(test), 1, count_star, 0, true), 0, &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 0);

    plan_ref compare =
        ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, ot_expr(test, PLAN_EXPR_PROP, 0, 9, 0, 1, col(test, 0)),
                ot_expr(test, PLAN_EXPR_PARAM, 0, 0, 0, 0));
    plan_ref filtered = count_columns(test, ot_scan(test, ot_label(test, 1), compare), 1);
    CN_CHECK(count_compile(test, funcs, count_agg(test, filtered, 1, count_star, 0, false), 0, &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 0 && params.predicate != 0);
    CN_CHECK(params.unused == 2);

    plan_ref both = ot_expr(test, PLAN_EXPR_AND, 0, 0, 0, 2, ot_label(test, 1), ot_label(test, 2));
    plan_ref two_labels = count_columns(test, ot_scan(test, both, 0), 1);
    CN_CHECK(count_compile(test, funcs, count_agg(test, two_labels, 1, count_star, 0, false), 0, &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 0);

    struct plan_create_item created = {.element = PLAN_ELEMENT_NODE, .out_col = 1};
    struct plan_writes creates = {0};
    CN_CHECK(plan_list_append(&test->arena, &creates.items, OT_PARAMS(test, created)) == CN_OK);
    plan_ref create = plan_test_node(test, PLAN_OP_CREATE, 1, 1,
                                     count_agg(test, labelled_scan(test), 1, count_star, 0, false), PT_WRITE(LABEL, 3));
    plan_ref writing = with_columns(test, ot_set(test, create, OT_PARAMS(test, creates), 0, 0), 2);
    CN_CHECK(count_compile(test, funcs, writing, 0, &out, &rows));
    CN_CHECK(scan_of(test, out, &scan, &params) && params.count == 0);

    if (funcs != nullptr) exec_funcs_close(funcs);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_count_scan)
{
    CN_CHECK(ot_run(count_scan_body));
}

/* A Scan whose one column is the node variable of group, as the lowering gives the node of a MATCH. */
static plan_ref count_var(struct plan_test *test, plan_ref node, uint32_t group)
{
    const struct plan_column column = {.type = {.tags = 1u << FMT_TAG_NODE}, .group = group, .kind = PLAN_COL_NODE};
    plan_ref columns = 0;
    struct plan_node *pinned = nullptr;
    if (node == 0 || plan_list_append(&test->arena, &columns, OT_PARAMS(test, column)) != CN_OK ||
        plan_node_pin(&test->arena, node, &pinned) != CN_OK)
        return 0;
    pinned->columns = columns;
    plan_node_unpin(&test->arena, node);
    return node;
}

/* Keyed inner join of two one-column scans, a and b; filtered puts a Filter above it, whose predicate the join takes.
 */
static plan_ref count_join_input(struct plan_test *test, bool filtered)
{
    plan_ref left = count_var(test, ot_scan(test, ot_label(test, 1), 0), 0);
    plan_ref right = count_var(test, ot_scan(test, ot_label(test, 1), 0), 1);
    plan_ref join = join_columns(test, ot_join(test, PLAN_JOIN_INNER, left, right, true), 2, 1);
    if (!filtered) return join;
    plan_ref less = ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, col(test, 0), col(test, 1));
    return join_columns(test, ot_filter(test, join, less), 2, 1);
}

/* Whether the column at index of columns has the integer tag only. */
static bool count_int_column(struct plan_test *test, plan_ref columns, uint64_t index)
{
    plan_ref ref = 0;
    struct plan_column column;
    return plan_list_get(&test->arena, columns, index, &ref) == CN_OK &&
           plan_arena_read(&test->arena, ref, &column, sizeof column) == CN_OK &&
           column.type.tags == 1u << FMT_TAG_INTEGER;
}

/* Whether item's one arg is column index. */
static bool count_item_column(struct plan_test *test, const struct plan_agg_item *item, uint64_t index)
{
    plan_ref arg = 0;
    struct plan_expr expr;
    return plan_list_get(&test->arena, item->args, 0, &arg) == CN_OK &&
           plan_arena_read(&test->arena, arg, &expr, sizeof expr) == CN_OK && expr.kind == PLAN_EXPR_COLUMN &&
           expr.arg == index;
}

/* Whether the first HashJoin below ref, if there is any, counts no pairs. */
static bool count_no_counted_join(struct plan_test *test, plan_ref ref)
{
    struct plan_node join;
    struct plan_join params;
    return join_find(test, ref, PLAN_OP_HASH_JOIN, &join) == 0 ||
           (plan_arena_read(&test->arena, join.params, &params, sizeof params) == CN_OK && params.count == 0);
}

static void count_join_checks(struct plan_test *test, const struct exec_funcs *funcs, int *failed)
{
    const uint32_t count_id = hash_func(funcs, "count", 0), min_id = hash_func(funcs, "min", 1),
                   row_id = exec_func_id(funcs, exec_agg_row_sum());
    CN_CHECK(count_id != UINT32_MAX && min_id != UINT32_MAX);
    const uint32_t count_star[] = {count_id}, min_of[] = {min_id};
    static struct ot_rows rows;
    plan_ref out = 0;
    struct plan_node join;
    struct plan_join params;
    struct plan_agg_item item;

    for (uint32_t i = 0; i < 2; i++) {
        const bool filtered = i == 1;
        CN_CHECK(count_compile(test, funcs, count_agg(test, count_join_input(test, filtered), 1, count_star, 0, false),
                               0, &out, &rows));
        CN_CHECK(join_find(test, out, PLAN_OP_HASH_JOIN, &join) != 0 &&
                 plan_arena_read(&test->arena, join.params, &params, sizeof params) == CN_OK);
        CN_CHECK(params.count == 1 && list_len(test, join.columns) == 3 && count_int_column(test, join.columns, 2));
        CN_CHECK(agg_item(test, out, 0, &item) && item.func == row_id && list_len(test, item.args) == 1 &&
                 count_item_column(test, &item, 2));
        CN_CHECK(count_compile(test, funcs, count_agg(test, count_join_input(test, filtered), 1, count_star, 0, false),
                               OPT_REWRITES_OFF, &out, &rows));
        CN_CHECK(count_no_counted_join(test, out) && agg_item(test, out, 0, &item) && item.func == count_id);
    }

    CN_CHECK(count_compile(test, funcs,
                           count_agg(test, count_join_input(test, false), 1, count_star, col(test, 0), false), 0, &out,
                           &rows));
    CN_CHECK(count_no_counted_join(test, out) && agg_item(test, out, 0, &item) && item.func == count_id);
    CN_CHECK(count_compile(test, funcs, count_agg(test, count_join_input(test, true), 1, min_of, col(test, 0), false),
                           0, &out, &rows));
    CN_CHECK(count_no_counted_join(test, out) && agg_item(test, out, 0, &item) && item.func == min_id);
    CN_CHECK(count_compile(test, funcs, count_agg(test, count_join_input(test, true), 1, count_star, 0, true), 0, &out,
                           &rows));
    CN_CHECK(count_no_counted_join(test, out));
}

static void count_join_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    count_join_checks(test, funcs, failed);
    if (funcs != nullptr) exec_funcs_close(funcs);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_count_join)
{
    CN_CHECK(ot_run(count_join_body));
}

/* The same keyed join with the right side on a smaller label. The ordering starts there and swaps the sides back under
 * a Project, which the count must see through. */
static plan_ref count_join_swapped_input(struct plan_test *test)
{
    plan_ref left = count_var(test, ot_scan(test, ot_label(test, 1), 0), 0);
    plan_ref right = count_var(test, ot_scan(test, ot_label(test, 2), 0), 1);
    return join_columns(test, ot_join(test, PLAN_JOIN_INNER, left, right, true), 2, 1);
}

static void count_join_swap_checks(struct plan_test *test, const struct exec_funcs *funcs, int *failed)
{
    const uint32_t count_id = hash_func(funcs, "count", 0), row_id = exec_func_id(funcs, exec_agg_row_sum());
    CN_CHECK(count_id != UINT32_MAX);
    const uint32_t count_star[] = {count_id};
    static struct ot_rows rows;
    plan_ref out = 0;
    struct plan_node join;
    struct plan_join params;
    struct plan_agg_item item;

    CN_CHECK(count_compile(test, funcs, count_agg(test, count_join_swapped_input(test), 1, count_star, 0, false), 0,
                           &out, &rows));
    CN_CHECK(join_find(test, out, PLAN_OP_HASH_JOIN, &join) != 0 &&
             plan_arena_read(&test->arena, join.params, &params, sizeof params) == CN_OK);
    CN_CHECK(params.count == 1 && list_len(test, join.columns) == 3 && count_int_column(test, join.columns, 2));
    CN_CHECK(count_rows_op(&rows, PLAN_OP_PROJECT) == 0);
    CN_CHECK(agg_item(test, out, 0, &item) && item.func == row_id && count_item_column(test, &item, 2));
}

static void count_join_swap_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    count_join_swap_checks(test, funcs, failed);
    if (funcs != nullptr) exec_funcs_close(funcs);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_count_join_swapped)
{
    CN_CHECK(ot_run(count_join_swap_body));
}

enum adj_shape { ADJ_ONE_HOP, ADJ_TWO_HOPS, ADJ_TO_BOUND, ADJ_INTO, ADJ_INTO_ANY };

/* A Scan of labels (0: every node) -> one Expand of type 4, or two, where the second makes a new node and is closed
 * back to the first (TO_BOUND, or ExpandInto, of type 4 or, for INTO_ANY, of any type). With write, a SET is on top. */
static plan_ref adj_plan(struct plan_test *test, plan_ref labels, uint32_t shape, bool write)
{
    plan_ref node = with_columns(test, ot_scan(test, labels, 0), 1);
    uint32_t width = 3;
    if (shape == ADJ_ONE_HOP) {
        node = ot_expand_at(test, node, 0, 1, 2, 4, PLAN_DIR_OUT, 0);
    } else {
        node = with_columns(test, ot_expand_at(test, node, 0, 1, 2, 4, PLAN_DIR_OUT, 0), 3);
        width = 4;
        if (shape == ADJ_TWO_HOPS) {
            node = ot_expand_at(test, node, 2, 3, 4, 4, PLAN_DIR_OUT, 0);
            width = 5;
        } else if (shape == ADJ_TO_BOUND) {
            node = ot_expand_at(test, node, 2, 3, 0, 4, PLAN_DIR_OUT, PLAN_PARAM_TO_BOUND);
        } else {
            struct plan_expand params = {.from_col = 2,
                                         .rel_col = 3,
                                         .to_col = 0,
                                         .direction = PLAN_DIR_OUT,
                                         .types = shape == ADJ_INTO ? ot_label(test, 4) : 0};
            node = plan_test_node(test, PLAN_OP_EXPAND_INTO, 1, 1, node, PT_READ(REL_EXISTENCE, PLAN_ID_ANY));
            node = ot_set(test, node, OT_PARAMS(test, params), 0, 0);
        }
    }
    node = with_columns(test, node, width);
    if (write) {
        node = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, node, PT_WRITE(PROP_KEY, 9));
        node = with_columns(test, node, width);
    }
    struct plan_result result = {0};
    for (uint32_t i = 0; i < width; i++)
        if (plan_list_append(&test->arena, &result.columns, i) != CN_OK) return 0;
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, node);
    return with_columns(test, ot_set(test, root, OT_PARAMS(test, result), 0, 0), width);
}

/* The number of Expands and ExpandIntos under ref that read their rows from adjacency arrays. */
static uint32_t adj_expands(struct plan_test *test, plan_ref ref)
{
    struct plan_node node;
    struct plan_expand params;
    uint32_t n = 0;
    if (opt_node_read(&test->arena, ref, &node) != CN_OK) return 0;
    if ((node.op == PLAN_OP_EXPAND || node.op == PLAN_OP_EXPAND_INTO) &&
        plan_arena_read(&test->arena, node.params, &params, sizeof params) == CN_OK &&
        (params.flags & PLAN_PARAM_ADJACENCY) != 0)
        n = params.adj_after == 50000 / 16 ? 1 : 100; /* a sixteenth of the relationships base_counts gives */
    for (uint32_t i = 0; i < node.child_count; i++) {
        plan_ref child = 0;
        if (plan_list_get(&test->arena, node.children, i, &child) == CN_OK) n += adj_expands(test, child);
    }
    return n;
}

static void adjacency_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    base_counts();
    plan_ref out = 0;
    CN_CHECK(ot_compile(test, adj_plan(test, 0, ADJ_TWO_HOPS, false), 0, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 2);
    CN_CHECK(ot_compile(test, adj_plan(test, 0, ADJ_ONE_HOP, false), 0, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 1);
    CN_CHECK(ot_compile(test, adj_plan(test, ot_label(test, 1), ADJ_TWO_HOPS, false), 0, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 0);
    CN_CHECK(ot_compile(test, adj_plan(test, 0, ADJ_TWO_HOPS, true), 0, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 0);
    CN_CHECK(ot_compile(test, adj_plan(test, 0, ADJ_ONE_HOP, false), OPT_REWRITES_OFF, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 0);
    CN_CHECK(ot_compile(test, adj_plan(test, 0, ADJ_TO_BOUND, false), 0, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 2);
    CN_CHECK(ot_compile(test, adj_plan(test, 0, ADJ_INTO, false), 0, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 2);
    CN_CHECK(ot_compile(test, adj_plan(test, 0, ADJ_INTO_ANY, false), 0, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 2);
    CN_CHECK(ot_compile(test, adj_plan(test, 0, ADJ_INTO_ANY, true), 0, &out, nullptr) == CN_OK);
    CN_CHECK(adj_expands(test, out) == 0);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_adjacency)
{
    CN_CHECK(ot_run(adjacency_body));
}
