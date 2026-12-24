/* Read segment ordering, MultiwayExpand, UniqueRels placement, the Eager pass on the physical plan, the pass cap, key
 * equality per comparison mode, Limit over a streaming chain, and histogram selectivity. */
#include "opt_test.h"

static plan_ref typed(struct plan_test *test, plan_ref expr, uint32_t tags)
{
    void *bytes = nullptr;
    if (expr == 0 || plan_arena_pin(&test->arena, expr, &bytes) != CN_OK) return 0;
    ((struct plan_expr *)bytes)->type.tags = tags;
    plan_arena_unpin(&test->arena, expr);
    return expr;
}

static plan_ref column(struct plan_test *test, uint64_t col, uint32_t tags)
{
    return typed(test, ot_expr(test, PLAN_EXPR_COLUMN, 0, col, 0, 0), tags);
}

/* PROP(key) of the element in column col, of any type. */
static plan_ref prop(struct plan_test *test, uint64_t key, uint64_t col)
{
    return typed(test, ot_expr(test, PLAN_EXPR_PROP, 0, key, 0, 1, column(test, col, 0)), UINT32_MAX);
}

static plan_ref equal(struct plan_test *test, plan_ref lhs, plan_ref rhs)
{
    return ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, lhs, rhs);
}

struct ot_buf {
    struct val_sink sink;
    uint8_t bytes[OT_HIST_VALUE_MAX];
    uint32_t len;
};

static cn_status ot_buf_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct ot_buf *buf = (struct ot_buf *)sink;
    if (n > sizeof buf->bytes - buf->len) return CN_ERR_ARGUMENT;
    memcpy(buf->bytes + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

struct ot_long {
    struct val_sink sink;
    uint8_t bytes[700];
    uint32_t len;
};

static cn_status ot_long_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct ot_long *buf = (struct ot_long *)sink;
    if (n > sizeof buf->bytes - buf->len) return CN_ERR_ARGUMENT;
    memcpy(buf->bytes + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

/* A constant integer, encoded in the arena. */
static plan_ref constant(struct plan_test *test, int64_t value)
{
    struct ot_buf buf = {.sink.write = ot_buf_write};
    const val_ref item = {.tag = FMT_TAG_INTEGER, .u.i = value};
    if (val_encode(&item, &buf.sink) != CN_OK) return 0;
    return typed(test, ot_expr(test, PLAN_EXPR_CONST, 0, ot_record(test, buf.bytes, buf.len), buf.len, 0),
                 1u << FMT_TAG_INTEGER);
}

static void set_mode(struct plan_test *test, uint8_t mode)
{
    const struct plan_sem sem = {.cmp_mode = mode};
    if (plan_sem_set(&test->arena, &sem) != CN_OK) CN_ASSERT(false);
}

/* An Expand with its own types expression. */
static plan_ref expand_types(struct plan_test *test, plan_ref input, uint32_t from, uint32_t rel, uint32_t dest,
                             plan_ref types, uint8_t direction, uint8_t flags)
{
    plan_ref node = plan_test_node(test, PLAN_OP_EXPAND, 1, 1, input, PT_READ(REL_EXISTENCE, PLAN_ID_ANY));
    return ot_set(test, node,
                  OT_PARAMS(test, (struct plan_expand){.from_col = from,
                                                       .rel_col = rel,
                                                       .to_col = dest,
                                                       .direction = direction,
                                                       .flags = flags,
                                                       .types = types}),
                  0, 0);
}

static plan_ref result(struct plan_test *test, plan_ref input)
{
    return plan_test_node(test, PLAN_OP_RESULT, 1, 0, input);
}

static uint32_t count_op(const struct ot_rows *rows, uint16_t kind)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < rows->n; i++) n += rows->row[i].op == kind;
    return n;
}

static bool compile_rows(struct plan_test *test, plan_ref root, uint32_t flags, struct ot_rows *rows, plan_ref *out)
{
    return ot_compile(test, root, flags, out, nullptr) == CN_OK && ot_explain(test, *out, rows);
}

/* The nth node of kind in preorder, or 0. */
static plan_ref find_op(struct plan_test *test, plan_ref root, uint16_t kind, uint32_t *nth)
{
    plan_ref stack[256];
    uint32_t depth = 0;
    stack[depth++] = root;
    while (depth > 0) {
        plan_ref ref = stack[--depth];
        struct plan_node node;
        if (opt_node_read(&test->arena, ref, &node) != CN_OK) return 0;
        if (node.op == kind && (*nth)-- == 0) return ref;
        for (uint32_t i = node.child_count; i > 0; i--) {
            if (depth == 256 || plan_list_get(&test->arena, node.children, i - 1, &stack[depth]) != CN_OK) return 0;
            depth++;
        }
    }
    return 0;
}

static plan_ref first_op(struct plan_test *test, plan_ref root, uint16_t kind, struct plan_node *out)
{
    uint32_t nth = 0;
    plan_ref ref = find_op(test, root, kind, &nth);
    if (ref == 0 || opt_node_read(&test->arena, ref, out) != CN_OK) return 0;
    return ref;
}

static void counts(void)
{
    ot_count(STAT_NODES, 0, 0, 10000);
    ot_count(STAT_NODES, 1, 0, 100);
    ot_count(STAT_NODES, 2, 0, 10);
    ot_count(STAT_RELS, 0, 0, 50000);
    ot_count(STAT_RELS, 4, 0, 20000);
    ot_count(STAT_RELS, 5, 0, 10);
}

/* (a:1)-[:t_ab]->(b)-[:t_bc]->(c)-[:t_ca]->(a); whole last edge's types and direction. */
static plan_ref triangle(struct plan_test *test, plan_ref closing, uint8_t direction)
{
    plan_ref node = ot_scan(test, ot_label(test, 1), 0);
    node = ot_expand_at(test, node, 0, 1, 2, 4, PLAN_DIR_OUT, 0);
    node = ot_expand_at(test, node, 2, 3, 4, 4, PLAN_DIR_OUT, 0);
    return result(test, expand_types(test, node, 4, 5, 0, closing, direction, PLAN_PARAM_TO_BOUND));
}

static void multiway_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    static struct ot_rows rows;
    plan_ref out = 0;
    // A typed triangle: the node bound last has two ranges.
    CN_CHECK(compile_rows(test, triangle(test, ot_label(test, 4), PLAN_DIR_OUT), 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_MULTIWAY_EXPAND) == 1);
    // A 4-clique: the third node has two ranges and the fourth has three.
    plan_ref node = ot_scan(test, ot_label(test, 1), 0);
    node = ot_expand_at(test, node, 0, 1, 2, 4, PLAN_DIR_OUT, 0);
    node = ot_expand_at(test, node, 0, 3, 4, 4, PLAN_DIR_OUT, 0);
    node = ot_expand_at(test, node, 0, 5, 6, 4, PLAN_DIR_OUT, 0);
    node = ot_expand_at(test, node, 2, 7, 4, 4, PLAN_DIR_OUT, PLAN_PARAM_TO_BOUND);
    node = ot_expand_at(test, node, 2, 8, 6, 4, PLAN_DIR_OUT, PLAN_PARAM_TO_BOUND);
    node = ot_expand_at(test, node, 4, 9, 6, 4, PLAN_DIR_OUT, PLAN_PARAM_TO_BOUND);
    CN_CHECK(compile_rows(test, result(test, node), 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_MULTIWAY_EXPAND) == 2);
    // An untyped, an undirected or a two-type closing edge gives Expand and ExpandInto.
    plan_ref two = ot_expr(test, PLAN_EXPR_OR, 0, 0, 0, 2, ot_label(test, 4), ot_label(test, 5));
    const plan_ref closings[3] = {0, ot_label(test, 4), two};
    const uint8_t directions[3] = {PLAN_DIR_OUT, PLAN_DIR_BOTH, PLAN_DIR_OUT};
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(compile_rows(test, triangle(test, closings[i], directions[i]), 0, &rows, &out));
        CN_CHECK(count_op(&rows, PLAN_OP_MULTIWAY_EXPAND) == 0 && count_op(&rows, PLAN_OP_EXPAND_INTO) == 1);
    }
    // A variable-length closing edge gives a PathSearch to the bound node.
    node = ot_scan(test, ot_label(test, 1), 0);
    node = ot_expand_at(test, node, 0, 1, 2, 4, PLAN_DIR_OUT, 0);
    node = ot_expand_at(test, node, 2, 3, 4, 4, PLAN_DIR_OUT, 0);
    node = plan_test_node(test, PLAN_OP_PATH_SEARCH, 1, 0, node);
    node =
        ot_set(test, node, OT_PARAMS(test, (struct plan_path_search){.from_col = 4, .to_col = 0, .path_col = 5}), 0, 0);
    CN_CHECK(compile_rows(test, result(test, node), 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_MULTIWAY_EXPAND) == 0 && count_op(&rows, PLAN_OP_PATH_SEARCH) == 1);
    // Rewrites off: the logical order.
    CN_CHECK(compile_rows(test, triangle(test, ot_label(test, 4), PLAN_DIR_OUT), OPT_REWRITES_OFF, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_MULTIWAY_EXPAND) == 0 && count_op(&rows, PLAN_OP_EXPAND_INTO) == 1);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_cycle_multiway)
{
    CN_CHECK(ot_run(multiway_body));
}

static void wide_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    // The mean degrees of types 10 to 15 over 10,000 nodes are 5, 4, 2, 3, 5, 6.
    static const int64_t rels[6] = {50000, 40000, 20000, 30000, 50000, 60000};
    for (uint32_t i = 0; i < 6; i++) ot_count(STAT_RELS, 10 + i, 0, rels[i]);
    // b1..b6 joined by a nearly empty type, then v from b1 and into v from b2..b6: v is bound last, from six ranges.
    plan_ref node = ot_scan(test, ot_label(test, 2), 0);
    for (uint32_t i = 0; i < 5; i++) node = ot_expand_at(test, node, 2 * i, 2 * i + 1, 2 * i + 2, 5, PLAN_DIR_OUT, 0);
    node = ot_expand_at(test, node, 0, 11, 12, 10, PLAN_DIR_OUT, 0);
    for (uint32_t i = 1; i < 6; i++)
        node = ot_expand_at(test, node, 2 * i, 12 + i, 12, 10 + i, PLAN_DIR_OUT, PLAN_PARAM_TO_BOUND);
    static struct ot_rows rows;
    plan_ref out = 0;
    CN_CHECK(compile_rows(test, result(test, node), 0, &rows, &out));
    // The four smallest degrees: 2, 3, 4, then the 5 of type 14 rather than the 5 of type 10, because its edge is
    // nearer the root (the smaller edge ordinal). ExpandInto above it binds the relationships of all six.
    struct plan_node multiway;
    struct plan_multiway_expand params;
    CN_CHECK(first_op(test, out, PLAN_OP_MULTIWAY_EXPAND, &multiway) != 0);
    CN_CHECK(plan_arena_read(&test->arena, multiway.params, &params, sizeof params) == CN_OK);
    uint64_t n_ranges = 0;
    CN_CHECK(plan_list_count(&test->arena, params.ranges, &n_ranges) == CN_OK && n_ranges == 4);
    uint32_t types = 0;
    for (uint32_t i = 0; i < 4; i++) {
        plan_ref ref = 0;
        struct plan_expand range;
        struct plan_expr type;
        CN_CHECK(plan_list_get(&test->arena, params.ranges, i, &ref) == CN_OK &&
                 plan_arena_read(&test->arena, ref, &range, sizeof range) == CN_OK);
        CN_CHECK(plan_arena_read(&test->arena, range.types, &type, sizeof type) == CN_OK && type.arg >= 10 &&
                 type.arg < 16);
        types |= 1u << (type.arg - 10);
    }
    CN_CHECK(types == (1u << 1 | 1u << 2 | 1u << 3 | 1u << 4));
    CN_CHECK(count_op(&rows, PLAN_OP_EXPAND_INTO) == 6 && count_op(&rows, PLAN_OP_MULTIWAY_EXPAND) == 1);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_cycle_wide)
{
    CN_CHECK(ot_run(wide_body));
}

static void uniq_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    // (a:1)-[r1]->(b)-[r2]->(c)-[r3]->(d) WHERE d:2, with all relationships distinct, then a path from a in the same
    // scope.
    plan_ref node = ot_scan(test, ot_label(test, 1), 0);
    for (uint32_t i = 0; i < 3; i++) node = ot_expand_at(test, node, 2 * i, 2 * i + 1, 2 * i + 2, 4, PLAN_DIR_OUT, 0);
    plan_ref has = ot_expr(test, PLAN_EXPR_HAS_LABELS, 0, 0, 0, 2, column(test, 6, 0), ot_label(test, 2));
    node = ot_filter(test, node, has);
    plan_ref cols = 0;
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(plan_list_append(&test->arena, &cols, 2 * i + 1) == CN_OK);
    node = plan_test_node(test, PLAN_OP_UNIQUE_RELS, 1, 0, node);
    node = ot_set(test, node, OT_PARAMS(test, (struct plan_unique_rels){.columns = cols, .scope = 1}), 0, 0);
    node = plan_test_node(test, PLAN_OP_PATH_SEARCH, 1, 0, node);
    node = ot_set(
        test, node,
        OT_PARAMS(test, (struct plan_path_search){.from_col = 0, .path_col = 7, .to_col = 8, .uniq_scope = 1}), 0, 0);
    static struct ot_rows rows;
    plan_ref out = 0;
    CN_CHECK(compile_rows(test, result(test, node), 0, &rows, &out));
    // Ordered from d, the label with 10 nodes, so the Scan of d is the deepest operator.
    struct plan_node scan, uniq, below, path;
    struct plan_scan scan_params;
    struct plan_expr label;
    CN_CHECK(first_op(test, out, PLAN_OP_SCAN, &scan) != 0);
    CN_CHECK(plan_arena_read(&test->arena, scan.params, &scan_params, sizeof scan_params) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, scan_params.labels, &label, sizeof label) == CN_OK && label.arg == 2);
    // UniqueRels right above the Expand that binds r1, the last relationship; the PathSearch above it is told the
    // three.
    plan_ref child = 0;
    CN_CHECK(first_op(test, out, PLAN_OP_UNIQUE_RELS, &uniq) != 0);
    CN_CHECK(plan_list_get(&test->arena, uniq.children, 0, &child) == CN_OK &&
             opt_node_read(&test->arena, child, &below) == CN_OK && below.op == PLAN_OP_EXPAND);
    struct plan_expand expand;
    CN_CHECK(plan_arena_read(&test->arena, below.params, &expand, sizeof expand) == CN_OK &&
             expand.direction == PLAN_DIR_IN);
    struct plan_path_search path_params;
    uint64_t bound = 0;
    CN_CHECK(first_op(test, out, PLAN_OP_PATH_SEARCH, &path) != 0);
    CN_CHECK(plan_arena_read(&test->arena, path.params, &path_params, sizeof path_params) == CN_OK &&
             plan_list_count(&test->arena, path_params.bound_rels, &bound) == CN_OK && bound == 3);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_uniquerels_reorder)
{
    CN_CHECK(ot_run(uniq_body));
}

/* (a:1)-[r:5]->(b:2), so path from a filling target, path and two bindings, one move whose row predicate is b and the
 * move's target, and path predicate is column read and r. */
static plan_ref path_plan(struct plan_test *test, uint8_t direction, uint32_t read)
{
    plan_ref node = ot_scan(test, ot_label(test, 1), 0);
    node = ot_expand_at(test, node, 0, 1, 2, 5, PLAN_DIR_OUT, 0);
    node =
        ot_filter(test, node, ot_expr(test, PLAN_EXPR_HAS_LABELS, 0, 0, 0, 2, column(test, 2, 0), ot_label(test, 2)));
    const struct plan_path_transition move = {.to_state = 1,
                                              .direction = direction,
                                              .row_predicate =
                                                  equal(test, column(test, 2, 0), column(test, PLAN_PATH_COL_TO, 0))};
    plan_ref moves = 0, accepting = 0, bindings = 0;
    if (plan_list_append(&test->arena, &moves, OT_PARAMS(test, move)) != CN_OK ||
        plan_list_append(&test->arena, &accepting, 1) != CN_OK ||
        plan_list_append(&test->arena, &bindings, 5) != CN_OK ||
        plan_list_append(&test->arena, &bindings, 6 | PLAN_PATH_BIND_ONE) != CN_OK)
        return 0;
    node = plan_test_node(test, PLAN_OP_PATH_SEARCH, 1, 0, node);
    const struct plan_path_search params = {.from_col = 0,
                                            .to_col = 3,
                                            .path_col = 4,
                                            .mode = PLAN_PATH_WALK,
                                            .transitions = moves,
                                            .accepting = accepting,
                                            .bindings = bindings,
                                            .predicate = equal(test, column(test, read, 0), column(test, 1, 0))};
    return result(test, ot_set(test, node, OT_PARAMS(test, params), 0, 0));
}

static void path_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    static struct ot_rows rows;
    plan_ref out = 0;
    CN_CHECK(compile_rows(test, path_plan(test, PLAN_DIR_OUT, 5), 0, &rows, &out));
    // Ordered from b, the label with 10 nodes. a comes from the Expand, and the path fills the next columns after it.
    struct plan_node scan, expand, path, below;
    struct plan_scan scan_params;
    struct plan_expand expand_params;
    struct plan_path_search params;
    struct plan_path_transition move;
    CN_CHECK(first_op(test, out, PLAN_OP_SCAN, &scan) != 0 && first_op(test, out, PLAN_OP_EXPAND, &expand) != 0 &&
             first_op(test, out, PLAN_OP_PATH_SEARCH, &path) != 0);
    CN_CHECK(plan_arena_read(&test->arena, scan.params, &scan_params, sizeof scan_params) == CN_OK &&
             plan_arena_read(&test->arena, expand.params, &expand_params, sizeof expand_params) == CN_OK &&
             plan_arena_read(&test->arena, path.params, &params, sizeof params) == CN_OK);
    CN_CHECK(expand_params.from_col == scan_params.out_col && params.from_col == expand_params.to_col);
    CN_CHECK(params.to_col == 3 && params.path_col == 4 && !(params.flags & PLAN_PARAM_TO_BOUND));
    uint64_t first = 0, second = 0;
    CN_CHECK(plan_list_get(&test->arena, params.bindings, 0, &first) == CN_OK &&
             plan_list_get(&test->arena, params.bindings, 1, &second) == CN_OK);
    CN_CHECK(first == 5 && second == (6 | PLAN_PATH_BIND_ONE));
    // The predicates are in the new columns, and the move's own target stays.
    plan_ref ref = 0, lhs = 0, rhs = 0;
    struct plan_expr compare, left, right;
    CN_CHECK(plan_list_get(&test->arena, params.transitions, 0, &ref) == CN_OK &&
             plan_arena_read(&test->arena, ref, &move, sizeof move) == CN_OK &&
             plan_arena_read(&test->arena, move.row_predicate, &compare, sizeof compare) == CN_OK &&
             plan_list_get(&test->arena, compare.children, 0, &lhs) == CN_OK &&
             plan_list_get(&test->arena, compare.children, 1, &rhs) == CN_OK &&
             plan_arena_read(&test->arena, lhs, &left, sizeof left) == CN_OK &&
             plan_arena_read(&test->arena, rhs, &right, sizeof right) == CN_OK);
    CN_CHECK(left.arg == scan_params.out_col && right.arg == PLAN_PATH_COL_TO);
    CN_CHECK(plan_arena_read(&test->arena, params.predicate, &compare, sizeof compare) == CN_OK &&
             plan_list_get(&test->arena, compare.children, 0, &lhs) == CN_OK &&
             plan_list_get(&test->arena, compare.children, 1, &rhs) == CN_OK &&
             plan_arena_read(&test->arena, lhs, &left, sizeof left) == CN_OK &&
             plan_arena_read(&test->arena, rhs, &right, sizeof right) == CN_OK);
    CN_CHECK(left.arg == 5 && right.arg == expand_params.rel_col);
    // A move without a relationship is not a hop, so the path keeps the row count of its input.
    struct plan_physical mine, input;
    CN_CHECK(compile_rows(test, path_plan(test, 0, 5), 0, &rows, &out) &&
             first_op(test, out, PLAN_OP_PATH_SEARCH, &path) != 0 &&
             plan_list_get(&test->arena, path.children, 0, &ref) == CN_OK &&
             opt_node_read(&test->arena, ref, &below) == CN_OK &&
             plan_arena_read(&test->arena, path.physical, &mine, sizeof mine) == CN_OK &&
             plan_arena_read(&test->arena, below.physical, &input, sizeof input) == CN_OK);
    CN_CHECK(mine.card.est == input.card.est);
    // The end and the input decide for all the paths to an end; the path and what it binds do not.
    for (uint32_t read = 3; read <= 6; read++)
        CN_CHECK(compile_rows(test, path_plan(test, PLAN_DIR_OUT, read), 0, &rows, &out) &&
                 first_op(test, out, PLAN_OP_PATH_SEARCH, &path) != 0 &&
                 plan_arena_read(&test->arena, path.params, &params, sizeof params) == CN_OK &&
                 params.end_predicate == (read == 3));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_path_bindings)
{
    CN_CHECK(ot_run(path_body));
}

/* SET n.key over a filter on n.k9 = 5 over the nodes of label 3, with the Eager pass already run on the logical plan.
 * No logical read meets the SET. */
static plan_ref set_plan(struct plan_test *test, uint64_t key)
{
    plan_ref node = ot_scan(test, ot_label(test, 3), 0);
    node = ot_filter(test, node, equal(test, prop(test, 9, 0), constant(test, 5)));
    node = plan_test_node(test, PLAN_OP_SET_PROPERTY, 1, 1, node, PT_WRITE(PROP_KEY, key));
    plan_ref root = result(test, node);
    CN_ASSERT(plan_place_eager(&test->arena, root) == CN_OK);
    return root;
}

static void big_label(void)
{
    ot_count(STAT_NODES, 0, 0, 2000000);
    ot_count(STAT_NODES, 3, 0, 1000000);
}

static void index_on(uint64_t label, uint64_t key)
{
    ot_store.indexes[ot_store.n_indexes++] = (struct cat_index){.id = 77,
                                                                .graph = 7,
                                                                .label = label,
                                                                .key_index = 3,
                                                                .props = {key},
                                                                .index_kind = CAT_INDEX_VALUE,
                                                                .element = CAT_ELEM_NODE,
                                                                .n_props = 1};
}

static void eager_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    big_label();
    static struct ot_rows logical, rows;
    plan_ref out = 0;
    // Without an index, the physical plan has the Eagers of the logical plan and no other.
    plan_ref root = set_plan(test, 9);
    CN_CHECK(ot_explain(test, root, &logical) && compile_rows(test, root, 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_SEEK) == 0 && count_op(&rows, PLAN_OP_EAGER) == count_op(&logical, PLAN_OP_EAGER));
    // With an index on k9, the Seek reads its KS_KEY entries, which the SET changes, so there is one more Eager between
    // them.
    index_on(3, 9);
    root = set_plan(test, 9);
    CN_CHECK(ot_explain(test, root, &logical) && compile_rows(test, root, 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_SEEK) == 1 &&
             count_op(&rows, PLAN_OP_EAGER) == count_op(&logical, PLAN_OP_EAGER) + 1);
    // A SET of a key that no index covers leaves the Seek without a barrier. SET n += $m writes every key.
    root = set_plan(test, 8);
    CN_CHECK(ot_explain(test, root, &logical) && compile_rows(test, root, 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_SEEK) == 1 && count_op(&rows, PLAN_OP_EAGER) == count_op(&logical, PLAN_OP_EAGER));
    root = set_plan(test, PLAN_ID_ANY);
    CN_CHECK(ot_explain(test, root, &logical) && compile_rows(test, root, 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_SEEK) == 1 &&
             count_op(&rows, PLAN_OP_EAGER) == count_op(&logical, PLAN_OP_EAGER) + 1);
    // A full-text index on k8 of label 3: a SET of k8 or of every key names it once for exec, and a SET of k9 does not.
    ot_store.indexes[ot_store.n_indexes++] = (struct cat_index){.id = 78,
                                                                .graph = 7,
                                                                .label = 3,
                                                                .props = {8, 6},
                                                                .index_kind = CAT_INDEX_FTS,
                                                                .element = CAT_ELEM_NODE,
                                                                .n_props = 2};
    static const uint64_t keys[] = {8, PLAN_ID_ANY, 9};
    for (uint32_t i = 0; i < 3; i++) {
        struct plan_node set;
        uint64_t n_writes = 0, named = 0;
        CN_CHECK(compile_rows(test, set_plan(test, keys[i]), 0, &rows, &out) &&
                 first_op(test, out, PLAN_OP_SET_PROPERTY, &set) != 0 &&
                 plan_effect_count(&test->arena, &set.writes, &n_writes) == CN_OK);
        for (uint64_t at = 0; at < n_writes; at++) {
            struct plan_effect effect;
            CN_CHECK(plan_effect_at(&test->arena, &set.writes, at, &effect) == CN_OK);
            named += effect.kind == PLAN_EFFECT_INDEX && effect.id == 78;
        }
        CN_CHECK(named == (keys[i] == 9 ? 0u : 1u));
    }
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_eager_stable)
{
    CN_CHECK(ot_run(eager_body));
}

static void pass_cap_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    // Ten Filters over a Scan: each pass moves the lowest one into the Scan, and the eighth pass is the last.
    static const uint16_t ops[] = {PLAN_OP_RESULT, PLAN_OP_FILTER, PLAN_OP_FILTER, PLAN_OP_SCAN};
    static struct ot_rows first, again;
    for (uint32_t run = 0; run < 3; run++) {
        plan_ref node = ot_scan(test, 0, 0);
        for (uint32_t i = 0; i < 10; i++)
            node = ot_filter(test, node, ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 0));
        plan_ref out = 0;
        CN_CHECK(compile_rows(test, result(test, node), 0, run == 0 ? &first : &again, &out));
        const struct ot_rows *rows = run == 0 ? &first : &again;
        CN_CHECK(rows->n == 4);
        for (uint32_t i = 0; i < 4; i++) {
            CN_CHECK(rows->row[i].op == ops[i]);
            CN_CHECK(run == 0 ||
                     (again.row[i].card.est == first.row[i].card.est &&
                      again.row[i].card.upper == first.row[i].card.upper && again.row[i].stats == first.row[i].stats &&
                      again.row[i].depth == first.row[i].depth));
        }
    }
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_pass_cap)
{
    CN_CHECK(ot_run(pass_cap_body));
}

/* n.k9 = value over the nodes of label 3 of graph 5, in mode. True when the plan is a Filter over a Seek, whose
 * parameters go to out. */
static bool rechecked_seek(struct plan_test *test, uint8_t mode, plan_ref value, struct plan_seek *out)
{
    set_mode(test, mode);
    plan_ref scan = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, PLAN_ID_ANY));
    scan = ot_set(
        test, scan,
        OT_PARAMS(test, (struct plan_scan){.element = PLAN_ELEMENT_NODE, .labels = ot_label(test, 3), .graph = 5}), 0,
        0);
    plan_ref node = ot_filter(test, scan, equal(test, prop(test, 9, 0), value));
    static struct ot_rows rows;
    static const uint16_t ops[] = {PLAN_OP_RESULT, PLAN_OP_FILTER, PLAN_OP_SEEK};
    plan_ref root = 0;
    struct plan_node seek;
    if (!compile_rows(test, result(test, node), 0, &rows, &root) || rows.n != 3) return false;
    for (uint32_t i = 0; i < 3; i++)
        if (rows.row[i].op != ops[i]) return false;
    return first_op(test, root, PLAN_OP_SEEK, &seek) != 0 &&
           plan_arena_read(&test->arena, seek.params, out, sizeof *out) == CN_OK;
}

/* A string constant of len bytes. */
static plan_ref long_string(struct plan_test *test, uint32_t len)
{
    static uint8_t text[600];
    static struct ot_long buf;
    if (len > sizeof text) return 0;
    memset(text, 'x', len);
    buf.sink.write = ot_long_write;
    buf.len = 0;
    const val_ref item = {.tag = FMT_TAG_STRING, .u.s = {text, len}};
    if (val_encode(&item, &buf.sink) != CN_OK) return 0;
    return typed(test, ot_expr(test, PLAN_EXPR_CONST, 0, ot_record(test, buf.bytes, buf.len), buf.len, 0),
                 1u << FMT_TAG_STRING);
}

/* The nodes of labels 1 and 2 joined on two columns of the given tags, in mode: whether the Join is keyed, with a
 * Filter or not. */
static bool key_join(struct plan_test *test, uint8_t mode, uint32_t tags, bool residual)
{
    set_mode(test, mode);
    plan_ref node =
        ot_join(test, PLAN_JOIN_CROSS, ot_scan(test, ot_label(test, 1), 0), ot_scan(test, ot_label(test, 2), 0), false);
    node = ot_filter(test, node, equal(test, column(test, 0, tags), column(test, 1, tags)));
    static struct ot_rows rows;
    plan_ref out = 0;
    struct plan_node join;
    struct plan_join params;
    if (!compile_rows(test, result(test, node), 0, &rows, &out) || first_op(test, out, PLAN_OP_JOIN, &join) == 0 ||
        plan_arena_read(&test->arena, join.params, &params, sizeof params) != CN_OK)
        return false;
    return params.left_keys != 0 && join.join_kind == PLAN_JOIN_INNER &&
           count_op(&rows, PLAN_OP_FILTER) == (residual ? 1u : 0u);
}

static void key_modes_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    big_label();
    index_on(3, 9);
    // Gremlin: has('x', 1) also matches a stored 1.0, which has another key. openCypher: the same integer, and a
    // 500-byte string, whose key past 400 bytes is cut with a hash. Every Seek only finds candidates under the Filter,
    // and names the index by its catalog id and the Scan's graph.
    struct plan_seek seek;
    CN_CHECK(rechecked_seek(test, VAL_CMP_GREMLIN, constant(test, 1), &seek));
    CN_CHECK(seek.index == 77 && seek.graph == 5 && seek.keyspace == FMT_KS_KEY);
    CN_CHECK(rechecked_seek(test, VAL_CMP_CYPHER, constant(test, 1), &seek) && seek.graph == 5);
    CN_CHECK(rechecked_seek(test, VAL_CMP_CYPHER, long_string(test, 500), &seek) && seek.index == 77);
    // No index, but a NOT NULL and a uniqueness constraint on k9: the Seek names the uniqueness constraint.
    ot_store.n_indexes = 0;
    const struct cat_constraint unique = {.id = 88,
                                          .graph = 7,
                                          .label = 3,
                                          .key_index = 4,
                                          .props = {9},
                                          .kind = CAT_CONSTRAINT_UNIQUE,
                                          .element = CAT_ELEM_NODE,
                                          .n_props = 1,
                                          .unique = true};
    ot_store.constraints[ot_store.n_constraints++] = (struct cat_constraint){.id = 89,
                                                                             .graph = 7,
                                                                             .label = 3,
                                                                             .props = {9},
                                                                             .kind = CAT_CONSTRAINT_NOT_NULL,
                                                                             .element = CAT_ELEM_NODE,
                                                                             .n_props = 1};
    ot_store.constraints[ot_store.n_constraints++] = unique;
    CN_CHECK(rechecked_seek(test, VAL_CMP_CYPHER, constant(test, 1), &seek) && seek.index == 88);
    // SPARQL value equality pairs 1 with 1.0e0: a keyed Join, with the equality again above it. openCypher floats: the
    // key alone, which never pairs NaN with NaN.
    const uint32_t numbers = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT;
    CN_CHECK(key_join(test, VAL_CMP_SPARQL_VALUE, numbers, true));
    CN_CHECK(key_join(test, VAL_CMP_CYPHER, 1u << FMT_TAG_FLOAT, false));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_eq_key_modes)
{
    CN_CHECK(ot_run(key_modes_body));
}

/* Gives node n node columns. The first group columns are in group 0. */
static plan_ref node_columns(struct plan_test *test, plan_ref node, uint32_t n, uint32_t group)
{
    plan_ref columns = 0;
    for (uint32_t col = 0; col < n; col++) {
        const struct plan_column column = {
            .type = {.tags = 1u << FMT_TAG_NODE}, .group = col < group ? 0 : group, .kind = PLAN_COL_NODE};
        plan_ref ref = 0;
        if (plan_arena_alloc(&test->arena, sizeof column, &ref) != CN_OK ||
            plan_arena_write(&test->arena, ref, &column, sizeof column) != CN_OK ||
            plan_list_append(&test->arena, &columns, ref) != CN_OK)
            return 0;
    }
    struct plan_node *pinned = nullptr;
    if (node == 0 || plan_node_pin(&test->arena, node, &pinned) != CN_OK) return 0;
    pinned->columns = columns;
    plan_node_unpin(&test->arena, node);
    return node;
}

/* The column that the PROP of a list's first key reads: from a Sort key record when sort_key is set, else from a Join
 * key expression. */
static uint64_t key_column(struct plan_test *test, plan_ref keys, bool sort_key)
{
    plan_ref ref = 0;
    struct plan_sort_key key = {0};
    struct plan_expr expr, operand;
    plan_ref child = 0;
    if (plan_list_get(&test->arena, keys, 0, &ref) != CN_OK) return UINT64_MAX;
    if (sort_key && (plan_arena_read(&test->arena, ref, &key, sizeof key) != CN_OK || (ref = key.expr) == 0))
        return UINT64_MAX;
    if (plan_arena_read(&test->arena, ref, &expr, sizeof expr) != CN_OK || expr.kind != PLAN_EXPR_PROP ||
        plan_list_get(&test->arena, expr.children, 0, &child) != CN_OK ||
        plan_arena_read(&test->arena, child, &operand, sizeof operand) != CN_OK || operand.kind != PLAN_EXPR_COLUMN)
        return UINT64_MAX;
    return operand.arg;
}

/* MATCH (a:1), (b:2) WHERE a.k = b.k AND a < b, as the front end lowers it (a Scan of b over a Scan of a). It becomes a
 * keyed inner Join run as a HashJoin, with its right key over the pair row, the rest as its predicate, and no Sort
 * under it. With rewrites off, the nested Scans stay, under no Join. */
static void equi_join_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    for (uint32_t off = 0; off < 2; off++) {
        plan_ref inner = node_columns(test, ot_scan(test, ot_label(test, 1), 0), 1, 0);
        plan_ref outer = plan_test_node(test, PLAN_OP_SCAN, 1, 1, inner, PT_READ(NODE_EXISTENCE, PLAN_ID_ANY));
        outer = ot_set(
            test, outer,
            OT_PARAMS(test,
                      (struct plan_scan){.element = PLAN_ELEMENT_NODE, .labels = ot_label(test, 2), .out_col = 1}),
            0, 0);
        outer = node_columns(test, outer, 2, 1);
        plan_ref less = ot_expr(test, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, column(test, 0, 0), column(test, 1, 0));
        plan_ref both = ot_expr(test, PLAN_EXPR_AND, 0, 0, 0, 2, equal(test, prop(test, 9, 0), prop(test, 9, 1)), less);
        plan_ref filter = node_columns(test, ot_filter(test, outer, both), 2, 1);
        static struct ot_rows rows;
        plan_ref out = 0;
        struct plan_node join;
        struct plan_join params;
        CN_CHECK(compile_rows(test, result(test, filter), off == 0 ? 0 : OPT_REWRITES_OFF, &rows, &out));
        if (off == 1) {
            CN_CHECK(count_op(&rows, PLAN_OP_JOIN) == 0 && count_op(&rows, PLAN_OP_HASH_JOIN) == 0 &&
                     count_op(&rows, PLAN_OP_SCAN) == 2);
            continue;
        }
        CN_CHECK(first_op(test, out, PLAN_OP_HASH_JOIN, &join) != 0 && join.join_kind == PLAN_JOIN_INNER);
        CN_CHECK(plan_arena_read(&test->arena, join.params, &params, sizeof params) == CN_OK);
        CN_CHECK(key_column(test, params.left_keys, false) == 0 && key_column(test, params.right_keys, false) == 1);
        CN_CHECK(count_op(&rows, PLAN_OP_JOIN) == 0 && count_op(&rows, PLAN_OP_SORT) == 0 &&
                 count_op(&rows, PLAN_OP_FILTER) == 0 && params.predicate != 0);
    }
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_equi_join)
{
    CN_CHECK(ot_run(equi_join_body));
}

static void no_blocking_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    // MATCH (n) OPTIONAL MATCH (n)-[:4]->(m) RETURN n, m LIMIT 46: the Apply and Scan below the Limit are charged for
    // their share of the rows the Limit takes: 46 of the 20,000 in the Apply, so 0.23 of the 100 pages in
    // the Scan.
    plan_ref inner =
        ot_expand(test, plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0), 4, PLAN_DIR_OUT, PLAN_PARAM_OPTIONAL);
    struct plan_apply apply_params = {.mark_col = PLAN_COL_NONE};
    CN_CHECK(plan_list_append(&test->arena, &apply_params.arguments, 0) == CN_OK);
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, ot_scan(test, 0, 0), inner);
    apply = ot_set(test, apply, OT_PARAMS(test, apply_params), PLAN_JOIN_LEFT, 0);
    plan_ref limit = plan_test_node(test, PLAN_OP_LIMIT, 1, 0, apply);
    limit = ot_set(test, limit, OT_PARAMS(test, (struct plan_limit){.limit = constant(test, 46)}), 0, 0);
    static struct ot_rows rows;
    plan_ref out = 0;
    CN_CHECK(compile_rows(test, result(test, limit), 0, &rows, &out));
    struct plan_node node;
    struct plan_physical physical;
    CN_CHECK(first_op(test, out, PLAN_OP_SCAN, &node) != 0);
    CN_CHECK(plan_arena_read(&test->arena, node.physical, &physical, sizeof physical) == CN_OK &&
             ot_near(physical.pages, 100 * 46 / 20000.0));
    // A Sort below the Limit reads all of its rows: the Scan is charged for all of its pages.
    limit = ot_limit(test, ot_sort(test, ot_scan(test, 0, 0)), false);
    CN_CHECK(compile_rows(test, result(test, limit), OPT_REWRITES_OFF, &rows, &out));
    CN_CHECK(first_op(test, out, PLAN_OP_SCAN, &node) != 0);
    CN_CHECK(plan_arena_read(&test->arena, node.physical, &physical, sizeof physical) == CN_OK &&
             ot_near(physical.pages, 100));
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_limit_no_blocking)
{
    CN_CHECK(ot_run(no_blocking_body));
}

/* A KS_HIST row of HIST_PROP for key 9, integers, on nodes, at bucket, which holds bytes as a BYTES value. */
static void hist_put(uint32_t bucket, const uint8_t *bytes, uint32_t len)
{
    struct ot_hist *row = &ot_store.hist[ot_store.n_hist++];
    const uint64_t subject[3] = {9, opt_type_class(FMT_TAG_INTEGER), PLAN_ELEMENT_NODE};
    opt_hist_key(7, HIST_PROP, subject, bucket, row->key);
    struct ot_buf buf = {.sink.write = ot_buf_write};
    const val_ref value = {.tag = FMT_TAG_BYTES, .u.s = {bytes, len}};
    CN_ASSERT(val_encode(&value, &buf.sink) == CN_OK);
    memcpy(row->value, buf.bytes, buf.len);
    row->len = buf.len;
}

/* The key prefix of an integer, as the bounds of the histogram hold it. */
static void prefix_of(int64_t value, uint8_t out[OPT_KEY_PREFIX])
{
    struct ot_buf buf = {.sink.write = ot_buf_write};
    const val_ref item = {.tag = FMT_TAG_INTEGER, .u.i = value};
    CN_ASSERT(val_key(&item, VAL_CMP_CYPHER, nullptr, &buf.sink) == CN_OK);
    memset(out, 0, OPT_KEY_PREFIX);
    memcpy(out, buf.bytes, buf.len < OPT_KEY_PREFIX ? buf.len : OPT_KEY_PREFIX);
}

static struct plan_card hist_card(struct plan_test *test, uint8_t oper, int64_t value, uint8_t *stats)
{
    plan_ref pred = ot_expr(test, PLAN_EXPR_COMPARE, oper, 0, 0, 2, prop(test, 9, 0), constant(test, value));
    static struct ot_rows rows;
    plan_ref out = 0;
    if (!compile_rows(test, result(test, ot_scan(test, 0, pred)), 0, &rows, &out))
        return (struct plan_card){-1, -1, -1};
    *stats = rows.row[1].stats;
    return rows.row[1].card;
}

static void hist_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    // 1,000 sampled rows of 10,000 nodes, 8,000 with k9: values up to 10 in bucket 1 (500 rows, 10 distinct), up to
    // 100 in bucket 2 (500 rows, 50 distinct); 7 is common, 200 rows.
    struct opt_hist_head head = {.sampled = 1000, .rows = 8000, .distinct = 60};
    prefix_of(1, head.min);
    prefix_of(100, head.max);
    uint8_t bytes[OPT_HIST_HEAD_BYTES];
    CN_CHECK(opt_hist_head_encode(&head, bytes) == CN_OK);
    hist_put(0, bytes, OPT_HIST_HEAD_BYTES);
    const struct {
        uint32_t bucket;
        int64_t bound;
        uint64_t rows_le, distinct;
    } items[3] = {{1, 10, 500, 10}, {2, 100, 1000, 50}, {OPT_HIST_MCV_FIRST, 7, 200, 1}};
    for (uint32_t i = 0; i < 3; i++) {
        struct opt_hist_row row = {.rows_le = items[i].rows_le, .distinct = items[i].distinct};
        uint8_t encoded[OPT_HIST_ROW_BYTES];
        prefix_of(items[i].bound, row.bound);
        CN_CHECK(opt_hist_encode(&row, encoded) == CN_OK);
        hist_put(items[i].bucket, encoded, OPT_HIST_ROW_BYTES);
    }
    // k9 = 5: 500 rows over 10 values of 1,000 sampled, times the 0.8 that has k9.
    uint8_t stats = 0;
    struct plan_card card = hist_card(test, PLAN_CMP_EQ, 5, &stats);
    CN_CHECK(ot_near(card.est, 10000 * 0.05 * 0.8) && (stats & PLAN_STATS_HIST));
    // k9 = 7, the common value: 200 of 1,000.
    card = hist_card(test, PLAN_CMP_EQ, 7, &stats);
    CN_CHECK(ot_near(card.est, 10000 * 0.2 * 0.8));
    // k9 < 10 takes the 500 rows at or below the first bound, and k9 > 10 takes the rest.
    card = hist_card(test, PLAN_CMP_LT, 10, &stats);
    CN_CHECK(ot_near(card.est, 10000 * 0.5 * 0.8));
    card = hist_card(test, PLAN_CMP_GT, 10, &stats);
    CN_CHECK(ot_near(card.est, 10000 * 0.5 * 0.8));
    // Past the last bound: no row.
    card = hist_card(test, PLAN_CMP_EQ, 1000, &stats);
    CN_CHECK(card.est == 0);
    // A read that fails is the error of the compile, never a default.
    plan_ref pred = equal(test, prop(test, 9, 0), constant(test, 5));
    plan_ref out = 0;
    ot_store.calls = 0;
    ot_store.fail_call = 0;
    CN_CHECK(ot_compile(test, result(test, ot_scan(test, 0, pred)), 0, &out, nullptr) == CN_OK);
    uint64_t calls = ot_store.calls;
    for (uint64_t call = 1; call <= calls; call++) {
        ot_store.calls = 0;
        ot_store.fail_call = call;
        ot_store.fail_status = CN_ERR_CORRUPT_PAGE;
        pred = equal(test, prop(test, 9, 0), constant(test, 5));
        CN_CHECK(ot_compile(test, result(test, ot_scan(test, 0, pred)), 0, &out, nullptr) == CN_ERR_CORRUPT_PAGE);
    }
    ot_store.fail_call = 0;
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_hist_selectivity)
{
    CN_CHECK(ot_run(hist_body));
}

static void cluster_put(uint64_t key, const uint8_t *bytes, uint32_t len)
{
    struct ot_hist *row = &ot_store.hist[ot_store.n_hist++];
    const uint64_t subject[3] = {FMT_KS_NPROP, key, 0};
    opt_hist_key(7, HIST_CLUSTER, subject, 0, row->key);
    struct ot_buf buf = {.sink.write = ot_buf_write};
    const val_ref value = {.tag = FMT_TAG_BYTES, .u.s = {bytes, len}};
    CN_ASSERT(val_encode(&value, &buf.sink) == CN_OK);
    memcpy(row->value, buf.bytes, buf.len);
    row->len = buf.len;
}

static void cluster_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    // 1,000 lookups into 100 leaves: 100 pages when every neighbour shares a leaf, and one page per key when none does.
    CN_CHECK(opt_lookup_pages(1000, 100, 1) == 100 && opt_lookup_pages(1000, 100, 0) == 1000);
    CN_CHECK(opt_lookup_pages(1000, 100, 0.5) == 550 && opt_lookup_pages(50, 100, 0) == 50);
    static struct opt_state state;
    state = (struct opt_state){
        .arena = &test->arena, .txn = (struct txn *)(void *)&ot_store, .run = &test->base.ctx, .graph = 7};
    double cluster = 0;
    CN_CHECK(opt_cluster(&state, FMT_KS_NPROP, 9, &cluster) == CN_OK && cluster == 1);
    // 40 adjacent pairs, 10 of them on one leaf. Another key has no row.
    uint8_t bytes[16] = {40, [8] = 10};
    cluster_put(9, bytes, sizeof bytes);
    CN_CHECK(opt_cluster(&state, FMT_KS_NPROP, 9, &cluster) == CN_OK && cluster == 0.25);
    CN_CHECK(opt_cluster(&state, FMT_KS_NPROP, 8, &cluster) == CN_OK && cluster == 1);
    // A row of another length is corrupt, and so is one with more shared pairs than pairs.
    ot_store.n_hist = 0;
    cluster_put(9, bytes, 15);
    CN_CHECK(opt_cluster(&state, FMT_KS_NPROP, 9, &cluster) == CN_ERR_CORRUPT_PAGE);
    ot_store.n_hist = 0;
    bytes[8] = 41;
    cluster_put(9, bytes, sizeof bytes);
    CN_CHECK(opt_cluster(&state, FMT_KS_NPROP, 9, &cluster) == CN_ERR_CORRUPT_PAGE);
    ot_store.n_hist = 0;
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_cluster_pages)
{
    CN_CHECK(ot_run(cluster_body));
}

/* The triangle with its edges typed by a name the dictionary has, and the same with a name it lacks. */
static plan_ref named_triangle(struct plan_test *test, plan_ref types)
{
    plan_ref node = ot_scan(test, ot_label(test, 1), 0);
    node = expand_types(test, node, 0, 1, 2, types, PLAN_DIR_OUT, 0);
    node = expand_types(test, node, 2, 3, 4, types, PLAN_DIR_OUT, 0);
    return result(test, expand_types(test, node, 4, 5, 0, types, PLAN_DIR_OUT, PLAN_PARAM_TO_BOUND));
}

static void multiway_named_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    counts();
    ot_count(STAT_RELS, 99, 0, 20000);
    ot_store.known_name = "KNOWS";
    ot_store.known_kind = FMT_NAME_RTYPE;
    static struct ot_rows rows;
    plan_ref out = 0;
    plan_ref knows = ot_expr(test, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, ot_name(test, FMT_NAME_RTYPE, "KNOWS"), 0);
    CN_CHECK(compile_rows(test, named_triangle(test, knows), 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_MULTIWAY_EXPAND) == 1 && count_op(&rows, PLAN_OP_EXPAND_INTO) == 2);
    // The range carries the id to which the name resolved, which the executor reads.
    struct plan_node multiway;
    struct plan_multiway_expand params;
    struct plan_expand range;
    struct plan_expr type;
    plan_ref range_ref = 0;
    CN_CHECK(first_op(test, out, PLAN_OP_MULTIWAY_EXPAND, &multiway) != 0);
    CN_CHECK(plan_arena_read(&test->arena, multiway.params, &params, sizeof params) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, params.ranges, 0, &range_ref) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, range_ref, &range, sizeof range) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, range.types, &type, sizeof type) == CN_OK && type.arg == 99);
    // A type name the dictionary lacks: no range, so Expand and ExpandInto as for an untyped edge.
    plan_ref follows = ot_expr(test, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, ot_name(test, FMT_NAME_RTYPE, "FOLLOWS"), 0);
    CN_CHECK(compile_rows(test, named_triangle(test, follows), 0, &rows, &out));
    CN_CHECK(count_op(&rows, PLAN_OP_MULTIWAY_EXPAND) == 0 && count_op(&rows, PLAN_OP_EXPAND_INTO) == 1);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_multiway_named)
{
    CN_CHECK(ot_run(multiway_named_body));
}
