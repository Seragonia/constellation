/* u_lang_columns_ops, u_lang_columns_shapes: lang_columns gives each operator its output columns: count, kind, type
 * tags, group and name.
 * u_lang_columns_context: an Argument sees an Apply's arguments, a Repeat body's input or an inline sub-plan's holder
 * input and arguments; Merge leaves the outer row out; columns already set stay; a gap is a value column; unbound
 * plans flag columns.
 * u_lang_columns_compile: lang_compile fills the columns before it validates. */
#include "exec.h"
#include "lang_test.h"
#include "val.h"

#define TAG(t)   (1u << (t))
#define ANY_TAGS PLAN_TYPE_ANY_TAGS

static struct lang_test *fixture;

static plan_ref obj(const void *src, uint32_t bytes)
{
    plan_ref ref = 0;
    void *pinned = nullptr;
    if (plan_arena_alloc(&fixture->arena, bytes, &ref) != CN_OK ||
        plan_arena_pin(&fixture->arena, ref, &pinned) != CN_OK)
        return 0;
    memcpy(pinned, src, bytes);
    plan_arena_unpin(&fixture->arena, ref);
    return ref;
}

static plan_ref list_of(uint32_t n, const plan_ref *items)
{
    plan_ref list = 0;
    for (uint32_t i = 0; i < n; i++)
        if (plan_list_append(&fixture->arena, &list, items[i]) != CN_OK) return 0;
    return list;
}

static plan_ref expr(uint8_t kind, uint64_t arg)
{
    struct plan_expr made = {.kind = kind, .arg = arg};
    return obj(&made, sizeof made);
}

/* A node of oper with params and up to two children (0 for none). */
static plan_ref node(uint16_t oper, const void *params, uint32_t bytes, plan_ref first, plan_ref second)
{
    plan_ref ref = 0;
    if (plan_node_new(&fixture->arena, oper, &ref) != CN_OK) return 0;
    if (first != 0 && plan_node_child_add(&fixture->arena, ref, first) != CN_OK) return 0;
    if (second != 0 && plan_node_child_add(&fixture->arena, ref, second) != CN_OK) return 0;
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&fixture->arena, ref, &pinned) != CN_OK) return 0;
    pinned->params = bytes > 0 ? obj(params, bytes) : 0;
    plan_node_unpin(&fixture->arena, ref);
    return ref;
}

static void set_join(plan_ref ref, uint8_t kind)
{
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&fixture->arena, ref, &pinned) != CN_OK) return;
    pinned->join_kind = kind;
    plan_node_unpin(&fixture->arena, ref);
}

static uint64_t width(plan_ref ref)
{
    struct plan_node *pinned = nullptr;
    uint64_t n = UINT64_MAX;
    if (plan_node_pin(&fixture->arena, ref, &pinned) != CN_OK) return n;
    plan_ref cols = pinned->columns;
    plan_node_unpin(&fixture->arena, ref);
    return plan_list_count(&fixture->arena, cols, &n) == CN_OK ? n : UINT64_MAX;
}

static struct plan_column column(plan_ref ref, uint64_t idx)
{
    struct plan_column col = {0};
    struct plan_node *pinned = nullptr;
    plan_ref item = 0;
    void *bytes = nullptr;
    if (plan_node_pin(&fixture->arena, ref, &pinned) != CN_OK) return col;
    plan_ref cols = pinned->columns;
    plan_node_unpin(&fixture->arena, ref);
    if (plan_list_get(&fixture->arena, cols, idx, &item) != CN_OK ||
        plan_arena_pin(&fixture->arena, item, &bytes) != CN_OK)
        return col;
    memcpy(&col, bytes, sizeof col);
    plan_arena_unpin(&fixture->arena, item);
    return col;
}

static bool is(plan_ref ref, uint64_t idx, uint8_t kind, uint32_t tags, uint32_t group)
{
    struct plan_column col = column(ref, idx);
    return col.kind == kind && col.type.tags == tags && col.group == group &&
           (col.type.flags & PLAN_TYPE_NULLABLE) != 0;
}

static cn_status fill(plan_ref root)
{
    return lang_columns(&fixture->arena, &fixture->base.ctx, root);
}

/* Sources, reads and element writers. */
static void sources_body(void *arg, uint32_t, int *failed)
{
    fixture = arg;
    // Argument with no caller: an empty row. Values: n_cols value columns of one group.
    plan_ref bare = node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0);
    struct plan_values values = {.n_rows = 1, .n_cols = 2};
    plan_ref vals = node(PLAN_OP_VALUES, &values, sizeof values, 0, 0);
    CN_CHECK(fill(bare) == CN_OK && width(bare) == 0);
    CN_CHECK(fill(vals) == CN_OK && width(vals) == 2 && is(vals, 0, PLAN_COL_VALUE, ANY_TAGS, 0) &&
             is(vals, 1, PLAN_COL_VALUE, ANY_TAGS, 0));
    // Scan, Expand to a new node, Expand to a bound one, Seek of relationships.
    struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .out_col = 2};
    plan_ref scanned = node(PLAN_OP_SCAN, &scan, sizeof scan, vals, 0);
    struct plan_expand expand = {.from_col = 2, .rel_col = 3, .to_col = 4, .direction = PLAN_DIR_OUT};
    plan_ref expanded = node(PLAN_OP_EXPAND, &expand, sizeof expand, scanned, 0);
    struct plan_expand into = {.from_col = 2, .rel_col = 5, .to_col = 4, .flags = PLAN_PARAM_TO_BOUND};
    plan_ref closed = node(PLAN_OP_EXPAND, &into, sizeof into, expanded, 0);
    struct plan_seek seek = {.keyspace = FMT_KS_OUT, .out_col = 6};
    plan_ref sought = node(PLAN_OP_SEEK, &seek, sizeof seek, closed, 0);
    CN_CHECK(fill(sought) == CN_OK && width(sought) == 7);
    CN_CHECK(is(sought, 1, PLAN_COL_VALUE, ANY_TAGS, 0) && is(sought, 2, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 2));
    CN_CHECK(is(sought, 3, PLAN_COL_RELATIONSHIP, TAG(FMT_TAG_RELATIONSHIP), 3) &&
             is(sought, 4, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 3));
    CN_CHECK(width(closed) == 6 && is(closed, 5, PLAN_COL_RELATIONSHIP, TAG(FMT_TAG_RELATIONSHIP), 5));
    CN_CHECK(is(sought, 6, PLAN_COL_RELATIONSHIP, ANY_TAGS, 6));
    // A quad Scan: s, p, o and the graph.
    struct plan_scan quads = {.element = PLAN_ELEMENT_QUAD, .out_col = 0};
    plan_ref quad_scan = node(PLAN_OP_SCAN, &quads, sizeof quads, 0, 0);
    CN_CHECK(fill(quad_scan) == CN_OK && width(quad_scan) == 4 && is(quad_scan, 3, PLAN_COL_VALUE, ANY_TAGS, 0));
    // PathSearch: to node, path, a last-element binding and a list binding.
    plan_ref bindings[] = {PLAN_PATH_BIND_ONE | 3, 4};
    struct plan_path_search search = {
        .from_col = 0, .to_col = 1, .path_col = 2, .bindings = list_of(2, bindings), .flags = 0};
    plan_ref one = node(PLAN_OP_VALUES, &(struct plan_values){.n_rows = 1, .n_cols = 1}, sizeof values, 0, 0);
    plan_ref searched = node(PLAN_OP_PATH_SEARCH, &search, sizeof search, one, 0);
    CN_CHECK(fill(searched) == CN_OK && width(searched) == 5);
    CN_CHECK(is(searched, 1, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 1) && is(searched, 2, PLAN_COL_PATH, ANY_TAGS, 1) &&
             is(searched, 3, PLAN_COL_VALUE, ANY_TAGS, 1) && is(searched, 4, PLAN_COL_VALUE, ANY_TAGS, 1));
    // To a bound node, with no path: nothing added.
    struct plan_path_search closing = {.from_col = 0, .to_col = 1, .path_col = PLAN_COL_NONE};
    plan_ref closing_search = node(PLAN_OP_PATH_SEARCH, &closing, sizeof closing, searched, 0);
    CN_CHECK(fill(closing_search) == CN_OK && width(closing_search) == 5);
    // Create a node and a relationship, Merge with its mark, Unwind, Load, a procedure's yields.
    struct plan_create_item items[] = {{.element = PLAN_ELEMENT_NODE, .out_col = 1},
                                       {.element = PLAN_ELEMENT_RELATIONSHIP, .out_col = 2}};
    plan_ref refs[] = {obj(&items[0], sizeof items[0]), obj(&items[1], sizeof items[1])};
    struct plan_writes create = {.items = list_of(2, refs)};
    plan_ref created = node(PLAN_OP_CREATE, &create, sizeof create, one, 0);
    struct plan_merge merge = {.pattern = list_of(1, refs), .flags = PLAN_MERGE_MARK, .created_col = 3};
    plan_ref merged = node(PLAN_OP_MERGE, &merge, sizeof merge, created, 0);
    struct plan_unwind unwind = {.out_col = 4};
    plan_ref unwound = node(PLAN_OP_UNWIND, &unwind, sizeof unwind, merged, 0);
    struct plan_load load = {0};
    plan_ref loaded = node(PLAN_OP_LOAD, &load, sizeof load, unwound, 0);
    plan_ref yields[] = {PLAN_COL_NONE, 6};
    struct plan_procedure_call call = {.yields = list_of(2, yields)};
    plan_ref called = node(PLAN_OP_PROCEDURE_CALL, &call, sizeof call, loaded, 0);
    CN_CHECK(fill(called) == CN_OK && width(called) == 7);
    CN_CHECK(is(created, 1, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 1) &&
             is(created, 2, PLAN_COL_RELATIONSHIP, TAG(FMT_TAG_RELATIONSHIP), 1));
    CN_CHECK(width(merged) == 4 && is(merged, 3, PLAN_COL_VALUE, ANY_TAGS, 3) && width(loaded) == 6);
    CN_CHECK(is(called, 4, PLAN_COL_VALUE, ANY_TAGS, 4) && is(called, 6, PLAN_COL_VALUE, ANY_TAGS, 6));
}

CN_TEST(u_lang_columns_ops)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sources_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* Rows reshaped: Project, Aggregate, Join, Apply, Union, Result, the empty and one-column roots. */
static void shapes_body(void *arg, uint32_t, int *failed)
{
    fixture = arg;
    struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .out_col = 0};
    plan_ref scanned = node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0);
    plan_ref filtered = node(PLAN_OP_FILTER, &(struct plan_filter){0}, sizeof(struct plan_filter), scanned, 0);
    plan_ref items[] = {expr(PLAN_EXPR_COLUMN, 0), expr(PLAN_EXPR_PARAM, 0)};
    struct plan_project keep = {.items = list_of(2, items), .keep_input = 1};
    plan_ref kept = node(PLAN_OP_PROJECT, &keep, sizeof keep, filtered, 0);
    struct plan_project narrow = {.items = list_of(1, items + 1)};
    plan_ref narrowed = node(PLAN_OP_PROJECT, &narrow, sizeof narrow, kept, 0);
    CN_CHECK(fill(narrowed) == CN_OK && width(filtered) == 1 && width(kept) == 3 && width(narrowed) == 1);
    CN_CHECK(is(kept, 1, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 1) && is(kept, 2, PLAN_COL_VALUE, ANY_TAGS, 1));
    CN_CHECK(is(narrowed, 0, PLAN_COL_VALUE, ANY_TAGS, 0));
    // Aggregate: keys then one column per function.
    plan_ref func = obj(&(struct plan_agg_item){0}, sizeof(struct plan_agg_item));
    struct plan_aggregate agg = {.keys = list_of(1, items), .functions = list_of(1, &func)};
    plan_ref grouped = node(PLAN_OP_AGGREGATE, &agg, sizeof agg, kept, 0);
    CN_CHECK(fill(grouped) == CN_OK && width(grouped) == 2 && is(grouped, 0, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 0) &&
             is(grouped, 1, PLAN_COL_VALUE, ANY_TAGS, 0));
    // Join: both sides, the left alone (semi) or with the mark.
    plan_ref sides[3][2];
    static const uint8_t kinds[] = {PLAN_JOIN_INNER, PLAN_JOIN_SEMI, PLAN_JOIN_MARK};
    plan_ref joins[3];
    for (uint32_t k = 0; k < 3; k++) {
        sides[k][0] = node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0);
        sides[k][1] = node(PLAN_OP_PROJECT, &keep, sizeof keep, node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0), 0);
        struct plan_join join = {.mark_col = 1};
        joins[k] = node(PLAN_OP_JOIN, &join, sizeof join, sides[k][0], sides[k][1]);
        set_join(joins[k], kinds[k]);
        CN_CHECK(fill(joins[k]) == CN_OK);
    }
    CN_CHECK(width(joins[0]) == 4 && is(joins[0], 0, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 0) &&
             is(joins[0], 1, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 1) && is(joins[0], 3, PLAN_COL_VALUE, ANY_TAGS, 2));
    CN_CHECK(width(joins[1]) == 1 && width(joins[2]) == 2 && is(joins[2], 1, PLAN_COL_VALUE, ANY_TAGS, 1));
    // Union by a column map: the first branch that names a column names it.
    plan_ref map0[] = {1, PLAN_COL_NONE}, map1[] = {0, 0};
    plan_ref maps[] = {list_of(2, map0), list_of(2, map1)};
    struct plan_set_op set = {.columns = list_of(2, maps)};
    plan_ref unioned = node(PLAN_OP_UNION, &set, sizeof set, kept, node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0));
    CN_CHECK(fill(unioned) == CN_OK && width(unioned) == 2 && is(unioned, 0, PLAN_COL_NODE, ANY_TAGS, 0) &&
             is(unioned, 1, PLAN_COL_NODE, ANY_TAGS, 0));
    // Result: the chosen columns under their names.
    plan_ref name = obj(&(struct plan_name){.len = 1}, sizeof(struct plan_name));
    plan_ref picks[] = {2};
    struct plan_result result = {.columns = list_of(1, picks), .names = list_of(1, &name)};
    plan_ref root = node(PLAN_OP_RESULT, &result, sizeof result, kept, 0);
    CN_CHECK(fill(root) == CN_OK && width(root) == 1 && column(root, 0).name == name);
    // Catalog: no column; ConstructTree: the tree; Explain: the plan text, whatever its child.
    plan_ref catalog = node(PLAN_OP_CATALOG, &(struct plan_catalog){0}, sizeof(struct plan_catalog), 0, 0);
    plan_ref tree = node(PLAN_OP_CONSTRUCT_TREE, &(struct plan_construct_tree){0}, sizeof(struct plan_construct_tree),
                         node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0), 0);
    plan_ref explain = node(PLAN_OP_EXPLAIN, nullptr, 0, kept, 0);
    CN_CHECK(fill(catalog) == CN_OK && width(catalog) == 0 && fill(tree) == CN_OK && width(tree) == 1);
    CN_CHECK(fill(explain) == CN_OK && width(explain) == 1 && is(explain, 0, PLAN_COL_VALUE, TAG(FMT_TAG_STRING), 0));
    // ConstructGraph: s, p and o.
    plan_ref graph = node(PLAN_OP_CONSTRUCT_GRAPH, &(struct plan_update_quads){0}, sizeof(struct plan_update_quads),
                          node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0), 0);
    CN_CHECK(fill(graph) == CN_OK && width(graph) == 3 && is(graph, 2, PLAN_COL_VALUE, ANY_TAGS, 0));
    // Intersect and Except without a map, and Minus: the first child's row.
    static const uint16_t firsts[] = {PLAN_OP_INTERSECT, PLAN_OP_EXCEPT, PLAN_OP_MINUS};
    for (uint32_t i = 0; i < 3; i++) {
        plan_ref set_node = node(firsts[i], &(struct plan_set_op){0}, sizeof(struct plan_set_op), kept,
                                 node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0));
        CN_CHECK(fill(set_node) == CN_OK && width(set_node) == 3 && is(set_node, 2, PLAN_COL_VALUE, ANY_TAGS, 1));
    }
    // A map that names a column its child lacks.
    plan_ref past[] = {7};
    plan_ref far_maps[] = {list_of(1, past), list_of(1, past)};
    struct plan_set_op far_set = {.columns = list_of(2, far_maps)};
    plan_ref far_union =
        node(PLAN_OP_UNION, &far_set, sizeof far_set, kept, node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0));
    CN_CHECK(fill(far_union) == CN_ERR_INTERNAL && strstr(fixture->base.error.message, "set operator") != nullptr);
    // The operators that pass their input's row through.
    static const uint16_t pass[] = {
        PLAN_OP_FILTER,        PLAN_OP_LIMIT,        PLAN_OP_DISTINCT,     PLAN_OP_SORT,
        PLAN_OP_TOP_K,         PLAN_OP_EAGER,        PLAN_OP_SIDE_EFFECT,  PLAN_OP_BARRIER,
        PLAN_OP_UNIQUE_RELS,   PLAN_OP_SET_PROPERTY, PLAN_OP_SET_LABELS,   PLAN_OP_REMOVE_PROPERTY,
        PLAN_OP_REMOVE_LABELS, PLAN_OP_DELETE,       PLAN_OP_UPDATE_QUADS, PLAN_OP_PROFILE};
    uint8_t zeroes[64] = {0};
    for (uint32_t i = 0; i < sizeof pass / sizeof pass[0]; i++) {
        plan_ref through = node(pass[i], zeroes, sizeof zeroes, kept, 0);
        CN_CHECK(fill(through) == CN_OK && width(through) == 3 && is(through, 1, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 1));
    }
    // The optimizer's and io's operators have no place in a lowered plan.
    static const uint16_t physical[] = {PLAN_OP_EXPAND_INTO,       PLAN_OP_MULTIWAY_EXPAND, PLAN_OP_SPOOL,
                                        PLAN_OP_AGG_FANOUT,        PLAN_OP_FILE_READ,       PLAN_OP_FILE_WRITE,
                                        PLAN_OP_PARQUET_TRANSPOSE, PLAN_OP_PARQUET_WRITE};
    for (uint32_t i = 0; i < sizeof physical / sizeof physical[0]; i++) {
        fixture->base.error.message[0] = 0;
        CN_CHECK(fill(node(physical[i], zeroes, sizeof zeroes, 0, 0)) == CN_ERR_INTERNAL &&
                 strstr(fixture->base.error.message, "optimizer or io") != nullptr);
    }
}

CN_TEST(u_lang_columns_shapes)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, shapes_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* Argument columns from the enclosing operator, kept columns, refusals and unbound plans. */
static void context_body(void *arg, uint32_t, int *failed)
{
    fixture = arg;
    struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .out_col = 1};
    struct plan_values values = {.n_rows = 1, .n_cols = 1};
    plan_ref outer = node(PLAN_OP_SCAN, &scan, sizeof scan, node(PLAN_OP_VALUES, &values, sizeof values, 0, 0), 0);
    // Apply: the inner Argument takes the outer columns the arguments name; left keeps the inner ones after.
    plan_ref inner_arg = node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0);
    plan_ref inner = node(PLAN_OP_FILTER, &(struct plan_filter){0}, sizeof(struct plan_filter), inner_arg, 0);
    plan_ref args[] = {1};
    struct plan_apply apply = {.arguments = list_of(1, args), .mark_col = PLAN_COL_NONE};
    plan_ref applied = node(PLAN_OP_APPLY, &apply, sizeof apply, outer, inner);
    set_join(applied, PLAN_JOIN_LEFT);
    CN_CHECK(fill(applied) == CN_OK && width(inner_arg) == 1 && is(inner_arg, 0, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 0));
    CN_CHECK(width(applied) == 3 && column(applied, 0).kind == PLAN_COL_VALUE && column(applied, 2).group == 2);
    // Repeat: the body's Argument sees the input row; the output is the input's.
    plan_ref body_arg = node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0);
    plan_ref repeat =
        node(PLAN_OP_REPEAT, &(struct plan_repeat){0}, sizeof(struct plan_repeat),
             node(PLAN_OP_SCAN, &scan, sizeof scan, node(PLAN_OP_VALUES, &values, sizeof values, 0, 0), 0), body_arg);
    CN_CHECK(fill(repeat) == CN_OK && width(body_arg) == 2 && width(repeat) == 2);
    // An inline sub-plan of a Project: the holder's first aux input columns, then one per SUBQUERY child.
    plan_ref local = expr(PLAN_EXPR_LOCAL, 0);
    struct plan_expr sub = {
        .kind = PLAN_EXPR_SUBQUERY, .arg = 1, .aux = 1, .child_count = 1, .children = list_of(1, &local)};
    struct plan_expr comp = {.kind = PLAN_EXPR_COMPREHENSION, .child_count = 1};
    plan_ref sub_ref = obj(&sub, sizeof sub);
    comp.children = list_of(1, &sub_ref);
    plan_ref item = obj(&comp, sizeof comp);
    struct plan_project holder = {.items = list_of(1, &item), .keep_input = 1};
    plan_ref sub_arg = node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0);
    plan_ref input = node(PLAN_OP_SCAN, &scan, sizeof scan, node(PLAN_OP_VALUES, &values, sizeof values, 0, 0), 0);
    plan_ref held = node(PLAN_OP_PROJECT, &holder, sizeof holder, input, sub_arg);
    CN_CHECK(fill(held) == CN_OK && width(sub_arg) == 2 && is(sub_arg, 1, PLAN_COL_VALUE, ANY_TAGS, 0));
    CN_CHECK(width(held) == 3);
    // The same sub-plan held by a Filter's test and by a PathSearch's move test.
    plan_ref filter_arg = node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0);
    struct plan_filter test = {.predicate = item};
    plan_ref tested = node(PLAN_OP_FILTER, &test, sizeof test, held, filter_arg);
    CN_CHECK(fill(tested) == CN_OK && width(filter_arg) == 2 && width(tested) == 3);
    struct plan_path_transition move = {.row_predicate = item};
    plan_ref move_ref = obj(&move, sizeof move);
    struct plan_path_search search = {
        .from_col = 1, .to_col = 3, .path_col = PLAN_COL_NONE, .transitions = list_of(1, &move_ref)};
    plan_ref path_arg = node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0);
    plan_ref searched = node(PLAN_OP_PATH_SEARCH, &search, sizeof search, tested, path_arg);
    CN_CHECK(fill(searched) == CN_OK && width(path_arg) == 2 && width(searched) == 4);
    // An Apply argument past the outer row.
    plan_ref past[] = {5};
    struct plan_apply far_apply = {.arguments = list_of(1, past), .mark_col = PLAN_COL_NONE};
    plan_ref far_applied =
        node(PLAN_OP_APPLY, &far_apply, sizeof far_apply, node(PLAN_OP_VALUES, &values, sizeof values, 0, 0),
             node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0));
    CN_CHECK(fill(far_applied) == CN_ERR_INTERNAL && strstr(fixture->base.error.message, "Argument column") != nullptr);
    // Merge under an Apply: its columns are numbered after the outer row, which its output leaves out. The match
    // row holds the node; the relationship and the mark come after it.
    struct plan_values two = {.n_rows = 1, .n_cols = 2};
    plan_ref merge_arg = node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0);
    struct plan_scan match_scan = {.element = PLAN_ELEMENT_NODE, .out_col = 2};
    plan_ref match_col = expr(PLAN_EXPR_COLUMN, 2);
    struct plan_project match_only = {.items = list_of(1, &match_col)};
    plan_ref match = node(PLAN_OP_PROJECT, &match_only, sizeof match_only,
                          node(PLAN_OP_SCAN, &match_scan, sizeof match_scan, merge_arg, 0), 0);
    struct plan_create_item made[] = {{.element = PLAN_ELEMENT_NODE, .out_col = 2},
                                      {.element = PLAN_ELEMENT_RELATIONSHIP, .out_col = 3, .from_col = 0, .to_col = 2}};
    plan_ref made_refs[] = {obj(&made[0], sizeof made[0]), obj(&made[1], sizeof made[1])};
    struct plan_merge merge = {.pattern = list_of(2, made_refs), .flags = PLAN_MERGE_MARK, .created_col = 4};
    plan_ref merged = node(PLAN_OP_MERGE, &merge, sizeof merge, match, 0);
    plan_ref both[] = {0, 1};
    struct plan_apply merge_apply = {.arguments = list_of(2, both), .mark_col = PLAN_COL_NONE};
    plan_ref merge_root =
        node(PLAN_OP_APPLY, &merge_apply, sizeof merge_apply, node(PLAN_OP_VALUES, &two, sizeof two, 0, 0), merged);
    set_join(merge_root, PLAN_JOIN_INNER);
    CN_CHECK(fill(merge_root) == CN_OK && width(merge_arg) == 2 && width(merged) == 3 && width(merge_root) == 5);
    CN_CHECK(is(merged, 0, PLAN_COL_NODE, TAG(FMT_TAG_NODE), 0) &&
             is(merged, 1, PLAN_COL_RELATIONSHIP, TAG(FMT_TAG_RELATIONSHIP), 1) &&
             is(merged, 2, PLAN_COL_VALUE, ANY_TAGS, 1) && is(merge_root, 4, PLAN_COL_VALUE, ANY_TAGS, 3));
    // Columns between the input and an added column that nothing fills are value columns of the operator's group.
    struct plan_unwind gap = {.out_col = 3};
    plan_ref gapped = node(PLAN_OP_UNWIND, &gap, sizeof gap, node(PLAN_OP_VALUES, &values, sizeof values, 0, 0), 0);
    CN_CHECK(fill(gapped) == CN_OK && width(gapped) == 4 && is(gapped, 1, PLAN_COL_VALUE, ANY_TAGS, 1) &&
             is(gapped, 2, PLAN_COL_VALUE, ANY_TAGS, 1) && is(gapped, 3, PLAN_COL_VALUE, ANY_TAGS, 1));
    // A child no SUBQUERY names is an internal error.
    struct plan_project plain = {.items = list_of(1, &local), .keep_input = 1};
    plan_ref orphan = node(PLAN_OP_PROJECT, &plain, sizeof plain, node(PLAN_OP_VALUES, &values, sizeof values, 0, 0),
                           node(PLAN_OP_ARGUMENT, nullptr, 0, 0, 0));
    CN_CHECK(fill(orphan) == CN_ERR_INTERNAL);
    CN_CHECK(strstr(fixture->base.error.message, "inline sub-plan") != nullptr);
    // Columns already set stay.
    plan_ref given = node(PLAN_OP_SCAN, &scan, sizeof scan, 0, 0);
    plan_ref col = obj(&(struct plan_column){.kind = PLAN_COL_VALUE}, sizeof(struct plan_column));
    plan_ref cols[] = {col, col, col};
    struct plan_node *pinned = nullptr;
    CN_CHECK(plan_node_pin(&fixture->arena, given, &pinned) == CN_OK);
    pinned->columns = list_of(3, cols);
    plan_node_unpin(&fixture->arena, given);
    CN_CHECK(fill(given) == CN_OK && width(given) == 3);
    // Where missing values are unbound, every new column may be unbound.
    struct plan_sem sem = {.missing = PLAN_MISSING_UNBOUND};
    CN_CHECK(plan_sem_set(&fixture->arena, &sem) == CN_OK);
    plan_ref unbound = node(PLAN_OP_VALUES, &values, sizeof values, 0, 0);
    CN_CHECK(fill(unbound) == CN_OK && (column(unbound, 0).type.flags & PLAN_TYPE_MAY_BE_UNBOUND) != 0);
    // Over quads a PathSearch ends at a term and its path is a list.
    sem.cmp_mode = VAL_CMP_SPARQL_TERM;
    CN_CHECK(plan_sem_set(&fixture->arena, &sem) == CN_OK);
    struct plan_path_search terms = {.from_col = 0, .to_col = 1, .path_col = 2};
    plan_ref term_search =
        node(PLAN_OP_PATH_SEARCH, &terms, sizeof terms, node(PLAN_OP_VALUES, &values, sizeof values, 0, 0), 0);
    CN_CHECK(fill(term_search) == CN_OK && width(term_search) == 3 && column(term_search, 1).kind == PLAN_COL_VALUE &&
             column(term_search, 1).type.tags == ANY_TAGS && column(term_search, 2).kind == PLAN_COL_VALUE);
    CN_CHECK(plan_sem_set(&fixture->arena, &(struct plan_sem){0}) == CN_OK);
    plan_ref bound = node(PLAN_OP_VALUES, &values, sizeof values, 0, 0);
    CN_CHECK(fill(bound) == CN_OK && (column(bound, 0).type.flags & PLAN_TYPE_MAY_BE_UNBOUND) == 0);
}

CN_TEST(u_lang_columns_context)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, context_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* A front end that sets a plan without columns: the compile fills them, so it validates. */
static cn_status plain_step(struct lang_compile *comp, bool *done)
{
    struct plan_values values = {.n_rows = 1, .n_cols = 1};
    plan_ref root = node(PLAN_OP_RESULT, &(struct plan_result){0}, sizeof(struct plan_result),
                         node(PLAN_OP_VALUES, &values, sizeof values, 0, 0), 0);
    *done = true;
    return root == 0 ? CN_ERR_INTERNAL : lang_compile_set_result(comp, root, nullptr);
}

static void compile_body(void *arg, uint32_t, int *failed)
{
    fixture = arg;
    static const struct lang_frontend frontend = {.step = plain_step};
    static struct lang_compile compile;
    static struct exec_ctx ctx; // larger than a test frame may be
    ctx = (struct exec_ctx){.run = fixture->base.ctx, .arena = &fixture->arena};
    memset(&compile, 0, sizeof compile);
    compile.frontend = &frontend;
    compile.ctx = &ctx;
    bool done = false;
    CN_CHECK(lang_compile_step(&compile, &done) == CN_OK && done);
    plan_ref root = lang_compile_result(&compile);
    struct plan_node *pinned = nullptr;
    CN_CHECK(root != 0 && plan_node_pin(&fixture->arena, root, &pinned) == CN_OK);
    plan_ref child = 0;
    CN_CHECK(plan_list_get(&fixture->arena, pinned->children, 0, &child) == CN_OK);
    plan_node_unpin(&fixture->arena, root);
    CN_CHECK(width(child) == 1 && width(root) == 0);
}

CN_TEST(u_lang_columns_compile)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, compile_body, &test));
    CN_CHECK(lang_test_stop(&test));
}
